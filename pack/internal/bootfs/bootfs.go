package bootfs

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"capabilityos/pack/internal/progress"
	"capabilityos/pack/internal/rootsync"
)

const (
	magic          = 0x53465442
	kindRegular    = 1
	flagExecutable = 1 << 0
	dataAlign      = 16
	headerBytes    = 104
	entryBytes     = 48
)

type Result struct {
	Path    string
	Entries int
	Bytes   int
	Skipped bool
}

type Options struct {
	Progress progress.Reporter
	Storage  *StorageOptions
}

type entry struct {
	ImagePath  string
	SourcePath string
	Data       []byte
	PathOffset uint32
	DataOffset uint64
}

func BuildImage(manifestPath string, outputPath string) (Result, error) {
	return BuildImageWithOptions(manifestPath, outputPath, Options{})
}

func BuildImageWithOptions(manifestPath string, outputPath string, opts Options) (Result, error) {
	span := progress.Use(opts.Progress).Start("bootfs image", 4)
	defer span.Close()
	image, entries, err := renderManifest(manifestPath, opts, span)
	if err != nil {
		return Result{}, err
	}
	span.Set(int64(entries+2), "checking existing bootfs image")
	if existing, err := os.ReadFile(outputPath); err == nil && bytes.Equal(existing, image) {
		span.Done("bootfs up-to-date")
		return Result{Path: outputPath, Entries: entries, Bytes: len(image), Skipped: true}, nil
	}
	if err := os.MkdirAll(filepath.Dir(outputPath), 0o755); err != nil {
		span.Fail("bootfs directory create failed")
		return Result{}, err
	}
	span.Set(int64(entries+3), "writing bootfs image")
	if err := os.WriteFile(outputPath, image, 0o644); err != nil {
		span.Fail("bootfs write failed")
		return Result{}, err
	}
	span.Done("bootfs built")
	return Result{Path: outputPath, Entries: entries, Bytes: len(image)}, nil
}

// ImageUpToDate reports whether outputPath already holds exactly the archive
// that manifestPath renders to. It never writes.
func ImageUpToDate(manifestPath string, outputPath string, opts Options) (bool, error) {
	image, _, err := renderManifest(manifestPath, opts, nil)
	if err != nil {
		return false, err
	}
	existing, err := os.ReadFile(outputPath)
	if os.IsNotExist(err) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	return bytes.Equal(existing, image), nil
}

func renderManifest(manifestPath string, opts Options, span progress.Span) ([]byte, int, error) {
	fail := func(message string) {
		if span != nil {
			span.Fail(message)
		}
	}
	if span != nil {
		span.Set(1, "loading bootfs manifest")
	}
	manifest, err := rootsync.LoadManifestWithOptionsProgress(manifestPath, rootsync.LoadOptions{CheckSymlinks: true}, span)
	if err != nil {
		fail("bootfs manifest failed")
		return nil, 0, err
	}
	if span != nil {
		span.SetTotal(int64(len(manifest.Files) + 4))
	}
	items := make([]entry, 0, len(manifest.Files))
	for index, spec := range manifest.Files {
		if span != nil {
			span.Set(int64(index), spec.ImagePath)
		}
		if spec.IsSymlink {
			fail("bootfs symlink unsupported")
			return nil, 0, fmt.Errorf("bootfs does not support symlink entry: %s", spec.ImagePath)
		}
		if spec.IsDeviceNode {
			fail("bootfs device node unsupported")
			return nil, 0, fmt.Errorf("bootfs does not support device node entry: %s", spec.ImagePath)
		}
		data, err := os.ReadFile(spec.SourcePath)
		if err != nil {
			fail("bootfs file read failed")
			return nil, 0, err
		}
		items = append(items, entry{
			ImagePath:  spec.ImagePath,
			SourcePath: spec.SourcePath,
			Data:       data,
		})
	}
	if opts.Storage != nil {
		policy, err := storageEntries(*opts.Storage)
		if err != nil {
			return nil, 0, err
		}
		for _, existing := range items {
			if existing.ImagePath == "/etc/pacha/root-fstype" || existing.ImagePath == "/etc/pacha/root-partuuid" || existing.ImagePath == "/etc/pacha/root-uuid" || existing.ImagePath == "/etc/pacha/storage-policy" {
				return nil, 0, fmt.Errorf("storage launch policy must be generated from the configured disk")
			}
		}
		items = append(items, policy...)
	}
	if span != nil {
		span.Set(int64(len(items)+1), "rendering bootfs image")
	}
	sort.Slice(items, func(i, j int) bool { return items[i].ImagePath < items[j].ImagePath })
	image, err := render(items)
	if err != nil {
		fail("bootfs render failed")
		return nil, 0, err
	}
	return image, len(items), nil
}

func render(items []entry) ([]byte, error) {
	stringBytes := 0
	for i := range items {
		if err := validateImagePath(items[i].ImagePath); err != nil {
			return nil, err
		}
		items[i].PathOffset = uint32(stringBytes)
		stringBytes += len(items[i].ImagePath)
	}
	entryTableOffset := uint64(headerBytes)
	stringTableOffset := entryTableOffset + uint64(entryBytes*len(items))
	dataOffset := align(stringTableOffset+uint64(stringBytes), dataAlign)
	cursor := dataOffset
	firstBySource := make(map[string]int, len(items))
	for i := range items {
		if items[i].SourcePath != "" {
			if first, ok := firstBySource[items[i].SourcePath]; ok &&
				bytes.Equal(items[first].Data, items[i].Data) {
				// Multiple paths may name the same BusyBox or loader image. An
				// entry owns its mode, but immutable payload bytes can be shared.
				items[i].DataOffset = items[first].DataOffset
				continue
			}
			firstBySource[items[i].SourcePath] = i
		}
		cursor = align(cursor, dataAlign)
		items[i].DataOffset = cursor
		cursor += uint64(len(items[i].Data))
	}
	image := make([]byte, cursor)
	binary.LittleEndian.PutUint32(image[0:4], magic)
	// The complete header extent is encoded directly; readers reject layouts
	// whose metadata does not describe this record, without version aliases.
	binary.LittleEndian.PutUint32(image[4:8], headerBytes)
	binary.LittleEndian.PutUint64(image[8:16], uint64(len(image)))
	binary.LittleEndian.PutUint32(image[16:20], uint32(len(items)))
	binary.LittleEndian.PutUint32(image[20:24], uint32(entryBytes*len(items)))
	binary.LittleEndian.PutUint64(image[24:32], entryTableOffset)
	binary.LittleEndian.PutUint64(image[32:40], stringTableOffset)
	binary.LittleEndian.PutUint64(image[40:48], uint64(stringBytes))
	binary.LittleEndian.PutUint64(image[48:56], dataOffset)
	binary.LittleEndian.PutUint64(image[56:64], uint64(len(image))-dataOffset)
	for index, item := range items {
		offset := int(entryTableOffset) + entryBytes*index
		binary.LittleEndian.PutUint32(image[offset:offset+4], item.PathOffset)
		binary.LittleEndian.PutUint16(image[offset+4:offset+6], uint16(len(item.ImagePath)))
		image[offset+6] = kindRegular
		image[offset+7] = flagsForPath(item.ImagePath)
		binary.LittleEndian.PutUint64(image[offset+8:offset+16], item.DataOffset)
		binary.LittleEndian.PutUint64(image[offset+16:offset+24], uint64(len(item.Data)))
		binary.LittleEndian.PutUint32(image[offset+24:offset+28], modeBitsForPath(item.ImagePath))
	}
	for _, item := range items {
		stringOffset := int(stringTableOffset) + int(item.PathOffset)
		copy(image[stringOffset:stringOffset+len(item.ImagePath)], item.ImagePath)
		copy(image[int(item.DataOffset):int(item.DataOffset)+len(item.Data)], item.Data)
	}
	return image, nil
}

func validateImagePath(path string) error {
	if len(path) < 2 || path[0] != '/' {
		return fmt.Errorf("invalid bootfs image path: %s", path)
	}
	if strings.HasSuffix(path, "/") || strings.Contains(path, "//") || strings.Contains(path, "/./") || strings.Contains(path, "/../") || strings.HasSuffix(path, "/.") || strings.HasSuffix(path, "/..") {
		return fmt.Errorf("invalid bootfs image path: %s", path)
	}
	return nil
}

func modeBitsForPath(path string) uint32 {
	if executablePath(path) {
		return 0o555
	}
	return 0o444
}

func flagsForPath(path string) byte {
	if executablePath(path) {
		return flagExecutable
	}
	return 0
}

func executablePath(path string) bool {
	// The live archive carries BusyBox under its normal /bin names, not .elf
	// suffixes. The archive has no symlink entries, so these aliases are files.
	// The musl interpreter must also retain executable mode when staged in RAM.
	return strings.HasSuffix(path, ".elf") ||
		strings.HasPrefix(path, "/bin/") || strings.HasPrefix(path, "/sbin/") ||
		strings.HasPrefix(path, "/usr/bin/") || strings.HasPrefix(path, "/usr/sbin/") ||
		(strings.HasPrefix(path, "/lib/pacha/lpr/") && strings.HasSuffix(path, ".so")) ||
		path == "/lib/ld-musl-x86_64.so.1" ||
		path == "/lib/linux/ld-musl-x86_64.so.1" ||
		path == "/usr/lib/pachaos/ld-musl-x86_64.so.1"
}

func align(value uint64, boundary uint64) uint64 {
	return (value + boundary - 1) &^ (boundary - 1)
}
