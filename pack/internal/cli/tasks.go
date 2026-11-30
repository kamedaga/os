package cli

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"

	"capabilityos/pack/internal/bootfs"
	bootloaderlimine "capabilityos/pack/internal/bootloader/limine"
	"capabilityos/pack/internal/buildsys"
	"capabilityos/pack/internal/config"
	"capabilityos/pack/internal/diskimage"
	"capabilityos/pack/internal/imagelock"
	"capabilityos/pack/internal/livebootfs"
	"capabilityos/pack/internal/manifests"
	"capabilityos/pack/internal/qemu"
	"capabilityos/pack/internal/rootsync"
	"capabilityos/pack/internal/ui"
	"github.com/spf13/cobra"
)

type invertedBoolValue struct {
	target *bool
}

func (value *invertedBoolValue) Set(raw string) error {
	parsed, err := strconv.ParseBool(raw)
	if err != nil {
		return err
	}
	*value.target = !parsed
	return nil
}

func (value *invertedBoolValue) String() string {
	return strconv.FormatBool(!*value.target)
}

func (value *invertedBoolValue) Type() string {
	return "bool"
}

func addIOMMUFlags(cmd *cobra.Command, enabled *bool) {
	cmd.Flags().BoolVar(enabled, "iommu", true, "enable the QEMU Intel IOMMU and virtio IOMMU platform feature (default)")
	cmd.Flags().Var(&invertedBoolValue{target: enabled}, "no-iommu", "disable the QEMU Intel IOMMU and virtio IOMMU platform feature")
	cmd.Flags().Lookup("no-iommu").NoOptDefVal = "true"
}

func buildCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "build",
		Short: "Build artifacts",
	}
	cmd.AddCommand(buildAllCommand(ctx))
	cmd.AddCommand(buildKernelCommand(ctx))
	cmd.AddCommand(buildUserlandCommand(ctx))
	cmd.AddCommand(buildLiveBootfsCommand(ctx))
	cmd.AddCommand(buildLiveImageCommand(ctx))
	return cmd
}

func buildAllCommand(ctx *context) *cobra.Command {
	var image bool
	cmd := &cobra.Command{
		Use:   "all",
		Short: "Build the Limine kernel and all enabled userland recipes",
		Args:  cobra.NoArgs,
		RunE: func(cmd *cobra.Command, args []string) error {
			selection := allStages()
			if image {
				return prepareLimineBootImage(ctx, &qemu.Options{}, selection)
			}
			_, userland, err := buildLimineArtifacts(ctx, selection)
			if err != nil {
				return err
			}
			return markDirtyArtifacts(ctx, userland.ChangedArtifacts)
		},
	}
	cmd.Flags().BoolVar(&image, "image", false, "also sync rootfs and package a Limine boot image")
	return cmd
}

func buildLiveImageCommand(ctx *context) *cobra.Command {
	var authorizedKeys string
	var overlaySpec, outputDir string
	var installerRootfs, installerSystemBootfs, liveDesktopBundle string
	cmd := &cobra.Command{
		Use:   "live-image",
		Short: "Build a separate RAM-root Limine image without syncing rootfs",
		RunE: func(cmd *cobra.Command, args []string) error {
			ui.Task("build:live-image")
			if installerRootfs != "" && outputDir == "" {
				outputDir = ".artifacts/installer-bootfs"
			}
			kernel, err := buildsys.BuildKernel(ctx.workspace, buildsys.KernelOptions{StepOverride: "limine", Progress: ui.NewProgressReporter()})
			if err != nil {
				return err
			}
			diagnostic, err := buildsys.BuildKernel(ctx.workspace, buildsys.KernelOptions{StepOverride: "boot-diag", Progress: ui.NewProgressReporter()})
			if err != nil {
				return err
			}
			if _, err := buildsys.BuildUserland(ctx.workspace, buildsys.UserlandOptions{AppID: "seed0boot", Progress: ui.NewProgressReporter()}); err != nil {
				return err
			}
			bootfs, err := livebootfs.Build(ctx.workspace, livebootfs.Options{
				AuthorizedKeysPath: authorizedKeys,
				OverlaySpecPath:    overlaySpec, InstallerMode: installerRootfs != "",
				OutputDir: outputDir,
			})
			if err != nil {
				return err
			}
			initApp, ok := ctx.workspace.App("seed0boot")
			if !ok {
				return fmt.Errorf("missing seed0boot app")
			}
			imageOutputDir := ctx.workspace.Path(livebootfs.OutputDir)
			if outputDir != "" {
				imageOutputDir = ctx.workspace.Path(outputDir)
			}
			if installerRootfs != "" && !filepath.IsAbs(installerRootfs) {
				installerRootfs = ctx.workspace.Path(installerRootfs)
			}
			if installerSystemBootfs != "" && !filepath.IsAbs(installerSystemBootfs) {
				installerSystemBootfs = ctx.workspace.Path(installerSystemBootfs)
			}
			if liveDesktopBundle != "" && !filepath.IsAbs(liveDesktopBundle) {
				liveDesktopBundle = ctx.workspace.Path(liveDesktopBundle)
			}
			installerUEFIEntry := ""
			if installerRootfs != "" {
				installerUEFIEntry = filepath.Join(imageOutputDir, "INSTALLER.EFI")
				if err := runExternal("bash",
					ctx.workspace.Path("pack", "scripts", "build_installer_uefi_entry.sh"),
					installerUEFIEntry); err != nil {
					return err
				}
			}
			result, err := bootloaderlimine.BuildImageWithOptions(ctx.workspace, bootloaderlimine.Inputs{
				KernelELF: kernel.Output, InitELF: ctx.workspace.ArtifactPath(initApp),
				BootfsImage: bootfs.Image, DiagnosticELF: diagnostic.Output,
			}, bootloaderlimine.Options{
				ImagePath:             filepath.Join(imageOutputDir, "limine-boot.img"),
				ConfigPath:            filepath.Join(imageOutputDir, "limine.conf"),
				InstallerPayload:      installerRootfs,
				InstallerSystemBootfs: installerSystemBootfs,
				LiveDesktopBundle:     liveDesktopBundle,
				InstallerUEFIEntry:    installerUEFIEntry,
				Progress:              ui.NewProgressReporter(),
			})
			if err != nil {
				return err
			}
			ui.KeyValues("Live image", [][2]string{
				{"image", ctx.workspace.Rel(result.Image)},
				{"bootfs", ctx.workspace.Rel(bootfs.Image)},
				{"kernel", kernelResultState(kernel)},
				{"diagnostic kernel", kernelResultState(diagnostic)},
			})
			return nil
		},
	}
	cmd.Flags().StringVar(&authorizedKeys, "ssh-authorized-key-file", "", "embed one local SSH public key in the live RAM root")
	cmd.Flags().StringVar(&overlaySpec, "overlay-spec", "", "add files from an optional live bootfs overlay")
	cmd.Flags().StringVar(&outputDir, "output-dir", "", "write a separate live image under this directory")
	cmd.Flags().StringVar(&installerRootfs, "installer-rootfs", "", "place an explicitly selected rootfs archive on a separate installer-data partition")
	cmd.Flags().StringVar(&installerSystemBootfs, "installer-system-bootfs", "", "ordinary storage-boot BOOTFS.IMG installed beside the selected rootfs")
	cmd.Flags().StringVar(&liveDesktopBundle, "live-desktop-bundle", "", "place an optional desktop archive on the installer-data partition")
	return cmd
}

func buildLiveBootfsCommand(ctx *context) *cobra.Command {
	var noBuild bool
	var installerMode bool
	var authorizedKeys string
	var overlaySpec, outputDir string
	cmd := &cobra.Command{
		Use:   "live-bootfs",
		Short: "Build a separate RAM-only console bootfs archive",
		RunE: func(cmd *cobra.Command, args []string) error {
			ui.Task("build:live-bootfs")
			result, err := livebootfs.Build(ctx.workspace, livebootfs.Options{
				NoBuild: noBuild, AuthorizedKeysPath: authorizedKeys,
				OverlaySpecPath: overlaySpec, InstallerMode: installerMode, OutputDir: outputDir,
			})
			if err != nil {
				return err
			}
			ui.KeyValues("Live bootfs", [][2]string{
				{"manifest", ctx.workspace.Rel(result.Manifest)},
				{"image", ctx.workspace.Rel(result.Image)},
				{"entries", fmt.Sprint(result.Entries)},
				{"bytes", fmt.Sprint(result.Bytes)},
			})
			return nil
		},
	}
	cmd.Flags().BoolVar(&noBuild, "no-build", false, "package existing userland artifacts without rebuilding")
	cmd.Flags().BoolVar(&installerMode, "installer", false, "include installer tools and read-only live package preparation")
	cmd.Flags().StringVar(&authorizedKeys, "ssh-authorized-key-file", "", "embed one local SSH public key in the live RAM root")
	cmd.Flags().StringVar(&overlaySpec, "overlay-spec", "", "add files from an optional live bootfs overlay")
	cmd.Flags().StringVar(&outputDir, "output-dir", "", "write a separate live bootfs under this directory")
	return cmd
}

func genCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "gen",
		Short: "Generate derived files",
	}
	cmd.AddCommand(genManifestsCommand(ctx))
	return cmd
}

func syncCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "sync",
		Short: "Sync images",
	}
	cmd.AddCommand(syncBootfsCommand(ctx))
	cmd.AddCommand(syncRootfsCommand(ctx))
	return cmd
}

func fsckCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "fsck",
		Short: "Check filesystem images",
	}
	cmd.AddCommand(fsckRootfsCommand(ctx))
	return cmd
}

func fsckRootfsCommand(ctx *context) *cobra.Command {
	return &cobra.Command{
		Use:   "rootfs",
		Short: "Check the rootfs partition read-only (ext4, XFS or Btrfs)",
		RunE: func(cmd *cobra.Command, args []string) error {
			partition, ok := ctx.workspace.Disk.Partitions["rootfs"]
			if !ok {
				return fmt.Errorf("missing disk.partitions.rootfs")
			}
			diskPath := ctx.workspace.Path(ctx.workspace.Disk.Image)
			locks, err := imagelock.Acquire(diskPath)
			if err != nil {
				return err
			}
			defer locks.Close()
			disk, err := os.Open(diskPath)
			if err != nil {
				return err
			}
			defer disk.Close()

			region, err := rootsync.OpenPartitionRegion(disk, partition.Index)
			if err != nil {
				return err
			}
			ui.Task("fsck:rootfs")
			if err := rootsync.CheckFilesystem(disk, region, partition.Format); err != nil {
				return err
			}
			ui.KeyValues("Rootfs fsck", [][2]string{
				{"disk", ctx.workspace.Rel(diskPath)},
				{"partition", fmt.Sprint(partition.Index)},
				{"filesystem", partition.Format},
				{"state", "clean"},
			})
			return nil
		},
	}
}

func qemuLimineCommand(ctx *context) *cobra.Command {
	var opts qemu.Options
	var prepare, requireFresh bool
	var only []string
	cmd := &cobra.Command{
		Use:   "qemu-limine",
		Short: "Boot QEMU through Limine BIOS",
		RunE: func(cmd *cobra.Command, args []string) error {
			if err := prepareOrCheckBoot(ctx, &opts, prepare, only, requireFresh); err != nil {
				return err
			}
			ui.Task("qemu:limine")
			opts.Progress = ui.NewProgressReporter()
			result, err := qemu.Run(ctx.workspace, opts)
			if err != nil {
				return err
			}
			state := "finished"
			if result.DryRun {
				state = "dry-run"
			} else if result.Started {
				state = "started"
			}
			ui.KeyValues("QEMU Limine", [][2]string{
				{"state", state},
				{"firmware", firstNonEmpty(opts.Firmware, "bios")},
				{"image", ctx.workspace.Rel(opts.LimineImage)},
				{"log", ctx.workspace.Rel(result.Log)},
				{"host time log", ctx.workspace.Rel(result.HostTimeLog)},
				{"command", qemuCommandLine(result.Command)},
			})
			return nil
		},
	}
	cmd.Flags().BoolVar(&prepare, "prepare", false, "build Limine kernel/userland/bootfs image before booting")
	addFreshnessFlags(cmd, &only, &requireFresh)
	cmd.Flags().BoolVar(&opts.NoKVM, "no-kvm", false, "run QEMU without KVM")
	addIOMMUFlags(cmd, &opts.IOMMU)
	cmd.Flags().BoolVar(&opts.NoNet, "no-net", false, "run QEMU without network")
	cmd.Flags().BoolVar(&opts.NoStorage, "no-storage", false, "omit the installed root disk (live boot)")
	cmd.Flags().BoolVar(&opts.Fast, "fast", true, "reduce QEMU-side diagnostics")
	cmd.Flags().BoolVar(&opts.DryRun, "dry-run", false, "print the QEMU command without launching")
	cmd.Flags().StringVar(&opts.Memory, "memory", "4G", "QEMU memory size")
	cmd.Flags().IntVar(&opts.CPUs, "cpus", 4, "QEMU virtual CPU count (1..256)")
	cmd.Flags().StringVar(&opts.Display, "display", "none", "QEMU display backend")
	cmd.Flags().StringVar(&opts.GraphicsProfile, "graphics", "2d", "QEMU graphics device: 2d or virgl")
	cmd.Flags().StringVar(&opts.InputProfile, "input-profile", "keyboard-mouse", "QEMU input devices: keyboard-mouse, keyboard-tablet, mouse-keyboard, or usb-hid")
	cmd.Flags().StringVar(&opts.Firmware, "firmware", "bios", "firmware path: bios or uefi")
	cmd.Flags().StringVar(&opts.LimineImage, "image", "", "Limine boot image path")
	cmd.Flags().StringArrayVar(&opts.ExtraArgs, "qemu-arg", nil, "append one raw QEMU argument; extra -drive image paths are not auto-locked")
	return cmd
}

func buildLimineArtifacts(ctx *context, selection prepareSelection) (string, buildsys.UserlandResult, error) {
	kernelOutput := buildsys.KernelOutputPath(ctx.workspace, "limine")
	var userland buildsys.UserlandResult
	if selection.Kernel {
		ui.Task("build:kernel:limine")
		kernel, err := buildsys.BuildKernel(ctx.workspace, buildsys.KernelOptions{
			StepOverride: "limine",
			Progress:     ui.NewProgressReporter(),
		})
		if err != nil {
			return "", userland, err
		}
		ui.KeyValues("Kernel", [][2]string{
			{"step", kernel.Step},
			{"state", kernelResultState(kernel)},
			{"output", ctx.workspace.Rel(kernel.Output)},
		})
	} else if err := requireFile(kernelOutput, "kernel output (add --only kernel)"); err != nil {
		return "", userland, err
	}

	if selection.Userland {
		ui.Task("build:userland")
		result, err := buildsys.BuildUserland(ctx.workspace, buildsys.UserlandOptions{AppIDs: selection.Apps, Progress: ui.NewProgressReporter()})
		if err != nil {
			return "", userland, err
		}
		printUserland(result)
		userland = result
	}
	return kernelOutput, userland, nil
}

func prepareLimineBootImage(ctx *context, opts *qemu.Options, selection prepareSelection) error {
	kernelOutput, userland, err := buildLimineArtifacts(ctx, selection)
	if err != nil {
		return err
	}
	if err := runRootfsSync(ctx, userland, false); err != nil {
		return err
	}

	ui.Task("gen:manifests")
	generated, err := generateOrReuseManifests(ctx, false)
	if err != nil {
		return err
	}
	ui.KeyValues("Manifests", [][2]string{
		{"bootfs", ctx.workspace.Rel(generated.Outputs.Bootfs)},
		{"bootfs entries", fmt.Sprint(generated.Bootfs)},
	})

	ui.Task("build:bootfs")
	bootfsPath := ctx.workspace.Path(ctx.workspace.Artifacts, "BOOTFS.IMG")
	image, err := bootfs.BuildImageWithOptions(generated.Outputs.Bootfs, bootfsPath, bootfsOptions(ctx, true))
	if err != nil {
		return err
	}
	ui.KeyValues("Bootfs", [][2]string{
		{"image", ctx.workspace.Rel(image.Path)},
		{"entries", fmt.Sprint(image.Entries)},
		{"bytes", fmt.Sprint(image.Bytes)},
	})

	initApp, ok := bootInitApp(ctx)
	if !ok {
		return fmt.Errorf("missing enabled boot app")
	}

	ui.Task("build:limine-image")
	limine, err := bootloaderlimine.BuildImageWithOptions(ctx.workspace, bootloaderlimine.Inputs{
		KernelELF:   kernelOutput,
		InitELF:     ctx.workspace.ArtifactPath(initApp),
		BootfsImage: image.Path,
	}, bootloaderlimine.Options{Progress: ui.NewProgressReporter()})
	if err != nil {
		return err
	}
	opts.LimineImage = limine.Image
	ui.KeyValues("Limine", [][2]string{
		{"state", limineImageState(limine)},
		{"image", ctx.workspace.Rel(limine.Image)},
		{"config", ctx.workspace.Rel(limine.Config)},
		{"limine", limine.Limine},
		{"bytes", fmt.Sprint(limine.FilesBytes)},
	})
	return nil
}

func taskStub(task string, use string) *cobra.Command {
	return &cobra.Command{
		Use:   use,
		Short: task + " task",
		RunE: func(cmd *cobra.Command, args []string) error {
			ui.Task(task)
			ui.Pending("not implemented yet")
			return nil
		},
	}
}

func qemuCommand(ctx *context) *cobra.Command {
	var opts qemu.Options
	var requireFresh bool
	var only []string
	cmd := &cobra.Command{
		Use:     "qemu",
		Aliases: []string{"run"},
		Short:   "Boot QEMU through Limine",
		RunE: func(cmd *cobra.Command, args []string) error {
			if err := prepareOrCheckBoot(ctx, &opts, opts.Prepare, only, requireFresh); err != nil {
				return err
			}
			ui.Task("qemu")
			var result qemu.Result
			var err error
			opts.Progress = ui.NewProgressReporter()
			result, err = qemu.Run(ctx.workspace, opts)
			if err != nil {
				return err
			}
			state := "finished"
			if result.DryRun {
				state = "dry-run"
			} else if result.Started {
				state = "started"
			}
			ui.KeyValues("QEMU", [][2]string{
				{"state", state},
				{"firmware", firstNonEmpty(opts.Firmware, "bios")},
				{"image", ctx.workspace.Rel(opts.LimineImage)},
				{"log", ctx.workspace.Rel(result.Log)},
				{"host time log", ctx.workspace.Rel(result.HostTimeLog)},
				{"command", qemuCommandLine(result.Command)},
			})
			if len(result.ConsoleCommand) > 0 {
				ui.KeyValues("Virtio Console", [][2]string{
					{"socket", result.ConsoleSocket},
					{"command", qemuCommandLine(result.ConsoleCommand)},
				})
			}
			return nil
		},
	}
	cmd.Flags().BoolVar(&opts.Prepare, "prepare", false, "build and sync boot/root filesystems before booting")
	addFreshnessFlags(cmd, &only, &requireFresh)
	cmd.Flags().BoolVar(&opts.NoBuild, "no-build", false, "deprecated no-op; qemu does not build by default")
	_ = cmd.Flags().MarkHidden("no-build")
	cmd.Flags().BoolVar(&opts.NewTerminal, "new-terminal", false, "open virtio-console in a new terminal window")
	cmd.Flags().BoolVar(&opts.NewTerminal, "terminal", false, "alias for --new-terminal")
	cmd.Flags().BoolVar(&opts.NoKVM, "no-kvm", false, "run QEMU without KVM")
	addIOMMUFlags(cmd, &opts.IOMMU)
	cmd.Flags().BoolVar(&opts.NoNet, "no-net", false, "run QEMU without virtio-net")
	cmd.Flags().BoolVar(&opts.NoStorage, "no-storage", false, "omit the installed root disk (live boot)")
	cmd.Flags().BoolVar(&opts.Fast, "fast", true, "reduce QEMU-side diagnostics")
	cmd.Flags().BoolVar(&opts.DryRun, "dry-run", false, "print the QEMU command without launching")
	cmd.Flags().StringVar(&opts.Memory, "memory", "4G", "QEMU memory size")
	cmd.Flags().IntVar(&opts.CPUs, "cpus", 4, "QEMU virtual CPU count (1..256)")
	cmd.Flags().StringVar(&opts.Display, "display", "none", "QEMU display backend")
	cmd.Flags().StringVar(&opts.GraphicsProfile, "graphics", "2d", "QEMU graphics device: 2d or virgl")
	cmd.Flags().StringVar(&opts.InputProfile, "input-profile", "keyboard-tablet", "QEMU input devices: keyboard-mouse, keyboard-tablet, mouse-keyboard, or usb-hid")
	cmd.Flags().StringVar(&opts.Console, "console", "pty", "virtio console backend: pty or off")
	cmd.Flags().StringVar(&opts.Firmware, "firmware", "bios", "firmware path: bios or uefi")
	cmd.Flags().StringVar(&opts.LimineImage, "image", "", "Limine boot image path")
	cmd.Flags().StringArrayVar(&opts.ExtraArgs, "qemu-arg", nil, "append one raw QEMU argument; extra -drive image paths are not auto-locked")
	return cmd
}

func testCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "test",
		Short: "Run tests",
		RunE: func(cmd *cobra.Command, args []string) error {
			return runSmokeTest(ctx, 45*time.Second, "[seed2_root] manifest scheduler done", false, false)
		},
	}
	cmd.AddCommand(smokeTestCommand(ctx))
	cmd.AddCommand(qemuTestCommand(ctx, "qemu"))
	return cmd
}

func smokeTestCommand(ctx *context) *cobra.Command {
	var timeout time.Duration
	var marker string
	var noKVM bool
	cmd := &cobra.Command{
		Use:   "smoke",
		Short: "Boot QEMU until the startup manifest completes",
		RunE: func(cmd *cobra.Command, args []string) error {
			return runSmokeTest(ctx, timeout, marker, noKVM, false)
		},
	}
	cmd.Flags().DurationVar(&timeout, "timeout", 30*time.Second, "maximum time to wait for the smoke marker")
	cmd.Flags().StringVar(&marker, "marker", "[seed2_root] manifest scheduler done", "serial log marker required for success")
	cmd.Flags().BoolVar(&noKVM, "no-kvm", false, "run QEMU without KVM")
	return cmd
}

func profileSmokeCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "smoke",
		Short: "Run focused boot smoke profiles",
	}
	cmd.AddCommand(profileRunCommand(ctx, "memory", "memory", "[seed0root] libc alloc probe completed state=2 exit=0", 30*time.Second))
	cmd.AddCommand(profileRunCommand(ctx, "fs-write", "fs-write", "[seed0root] storage clean checkpoint status=0", 30*time.Second))
	cmd.AddCommand(profileRunCommand(ctx, "all", "all", "[seed0root] storage clean checkpoint status=0", 30*time.Second))
	return cmd
}

func profileBenchCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "bench",
		Short: "Run focused boot benchmark profiles",
	}
	cmd.AddCommand(profileRunCommand(ctx, "runtime", "chibicc", "[seed0root] storage clean checkpoint status=0", 30*time.Second))
	return cmd
}

func profileRunCommand(ctx *context, use string, profile string, marker string, defaultTimeout time.Duration) *cobra.Command {
	var timeout time.Duration
	var noKVM bool
	cmd := &cobra.Command{
		Use:   use,
		Short: "Boot with seed0root profile " + profile,
		RunE: func(cmd *cobra.Command, args []string) error {
			return runSeed0rootProfile(ctx, profile, marker, timeout, noKVM)
		},
	}
	cmd.Flags().DurationVar(&timeout, "timeout", defaultTimeout, "maximum time to wait for the profile marker")
	cmd.Flags().BoolVar(&noKVM, "no-kvm", false, "run QEMU without KVM")
	return cmd
}

func runSeed0rootProfile(ctx *context, profile string, marker string, timeout time.Duration, noKVM bool) (err error) {
	if timeout <= 0 {
		timeout = 30 * time.Second
	}
	if err := writeSeed0rootBootProfile(ctx, profile); err != nil {
		return err
	}
	defer func() {
		restoreErr := restoreSeed0rootBootProfile(ctx)
		if err == nil {
			err = restoreErr
		}
	}()

	var prepareOpts qemu.Options
	if err := prepareLimineBootImage(ctx, &prepareOpts, allStages()); err != nil {
		return err
	}
	scratchDir, scratchImage, scratchDisk, err := createSeed0rootProfileScratch(ctx, prepareOpts.LimineImage)
	if err != nil {
		return err
	}
	defer os.RemoveAll(scratchDir)

	ui.Task("smoke:" + profile)
	result, smokeErr := qemu.Smoke(ctx.workspace, qemu.SmokeOptions{
		Timeout:     timeout,
		NoKVM:       noKVM,
		LimineImage: scratchImage,
		DiskImage:   scratchDisk,
		Marker:      marker,
		Progress:    ui.NewProgressReporter(),
	})
	state := "passed"
	if smokeErr != nil {
		state = "failed"
	}
	ui.KeyValues("Boot Profile", [][2]string{
		{"state", state},
		{"profile", profile},
		{"marker", result.Marker},
		{"timeout", result.Timeout.String()},
		{"serial", ctx.workspace.Rel(result.Serial)},
		{"qemu log", ctx.workspace.Rel(result.Log)},
	})
	return smokeErr
}

func writeSeed0rootBootProfile(ctx *context, profile string) error {
	path := ctx.workspace.Path(".artifacts", "seed0root_boot_profile.txt")
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	if !strings.HasSuffix(profile, "\n") {
		profile += "\n"
	}
	return os.WriteFile(path, []byte(profile), 0o644)
}

func createSeed0rootProfileScratch(ctx *context, bootSource string) (string, string, string, error) {
	if bootSource == "" {
		bootSource = ctx.workspace.Path(ctx.workspace.Artifacts, "limine-boot.img")
	}
	rootSource := ctx.workspace.Path(ctx.workspace.Disk.Image)
	locks, err := imagelock.Acquire(bootSource, rootSource)
	if err != nil {
		return "", "", "", err
	}
	defer locks.Close()

	scratchDir, err := os.MkdirTemp(ctx.workspace.Path(ctx.workspace.Artifacts), "seed0root-profile-")
	if err != nil {
		return "", "", "", err
	}
	keepScratch := false
	defer func() {
		if !keepScratch {
			_ = os.RemoveAll(scratchDir)
		}
	}()
	bootDest := filepath.Join(scratchDir, "limine-boot.img")
	rootDest := filepath.Join(scratchDir, "disk.img")
	if err := copySeed0rootProfileImage(bootSource, bootDest); err != nil {
		return "", "", "", fmt.Errorf("boot scratch copy failed: %w", err)
	}
	if err := copySeed0rootProfileImage(rootSource, rootDest); err != nil {
		return "", "", "", fmt.Errorf("rootfs scratch copy failed: %w", err)
	}
	keepScratch = true
	return scratchDir, bootDest, rootDest, nil
}

func copySeed0rootProfileImage(source string, dest string) error {
	cmd := exec.Command("cp", "--reflink=auto", "--sparse=always", "--", source, dest)
	if output, err := cmd.CombinedOutput(); err != nil {
		return fmt.Errorf("%w: %s", err, strings.TrimSpace(string(output)))
	}
	return nil
}

func restoreSeed0rootBootProfile(ctx *context) error {
	if err := writeSeed0rootBootProfile(ctx, ""); err != nil {
		return err
	}
	ui.Task("restore:seed0root-profile")
	userland, err := buildsys.BuildUserland(ctx.workspace, buildsys.UserlandOptions{
		AppID:    "seed0root_boot_profile",
		Progress: ui.NewProgressReporter(),
	})
	if err != nil {
		return err
	}
	printUserland(userland)
	return runRootfsSync(ctx, userland, false)
}

func qemuTestCommand(ctx *context, use string) *cobra.Command {
	var opts qemu.TTYTestOptions
	var consoleShell bool
	cmd := &cobra.Command{
		Use:   use,
		Short: "Run QEMU TTY interaction test",
		RunE: func(cmd *cobra.Command, args []string) (runErr error) {
			if consoleShell {
				if err := writeSeed0rootBootProfile(ctx, "console-shell"); err != nil {
					return err
				}
				defer func() {
					restoreErr := restoreSeed0rootBootProfile(ctx)
					if restoreErr == nil {
						return
					}
					if runErr == nil {
						runErr = restoreErr
					} else {
						runErr = fmt.Errorf(
							"%v; console shell profile restore failed: %w",
							runErr, restoreErr)
					}
				}()

				ui.Task("activate:console-shell")
				userland, err := buildsys.BuildUserland(
					ctx.workspace,
					buildsys.UserlandOptions{
						AppID:    "seed0root_boot_profile",
						Progress: ui.NewProgressReporter(),
					})
				if err != nil {
					return err
				}
				printUserland(userland)
				if err := runRootfsSync(ctx, userland, false); err != nil {
					return err
				}
			}

			ui.Task("test:qemu")
			opts.Progress = ui.NewProgressReporter()
			result, err := qemu.TTYTest(ctx.workspace, opts)
			state := "passed"
			if err != nil {
				state = "failed"
			}
			rows := [][2]string{
				{"state", state},
				{"boot marker", result.BootMarker},
				{"timeout", result.Timeout.String()},
				{"sent", fmt.Sprint(result.Sent)},
				{"expected", dash(strings.Join(result.Expected, ", "))},
				{"matched", dash(strings.Join(result.Matched, ", "))},
				{"serial", ctx.workspace.Rel(result.Serial)},
				{"console", ctx.workspace.Rel(result.Console)},
				{"host time log", ctx.workspace.Rel(result.HostTimeLog)},
				{"qemu log", ctx.workspace.Rel(result.Log)},
				{"socket", result.ConsoleSocket},
			}
			if result.Python != "" {
				rows = append(rows,
					[2]string{"python", result.Python},
					[2]string{"python log", ctx.workspace.Rel(result.PythonLog)},
				)
			}
			if len(result.Screendumps) != 0 {
				rows = append(rows, [2]string{"screendumps", strings.Join(result.Screendumps, ", ")})
			}
			ui.KeyValues("QEMU Test", rows)
			if err != nil {
				return err
			}
			return nil
		},
	}
	cmd.Flags().DurationVar(&opts.Timeout, "timeout", 30*time.Second, "maximum time to wait for boot and console expectations")
	cmd.Flags().StringVar(&opts.BootMarker, "boot-marker", "[termd] linux tty hvc open ready index=0 handle=", "serial log marker required before sending input")
	cmd.Flags().StringVar(&opts.ConsoleReadyMarker, "console-ready-marker", "", "console output required before sending input (for shell readiness)")
	cmd.Flags().StringArrayVar(&opts.Send, "send", nil, "string to send to the TTY; repeatable")
	cmd.Flags().StringArrayVar(&opts.Expect, "expect", nil, "serial or console output substring required for success; repeatable")
	cmd.Flags().StringVar(&opts.Python, "python", "", "python3 script for detailed TTY testing")
	cmd.Flags().BoolVar(&consoleShell, "console-shell", false, "select the rootfs console shell boot profile for this test and restore startx afterward")
	cmd.Flags().BoolVar(&opts.NoKVM, "no-kvm", false, "run QEMU without KVM")
	addIOMMUFlags(cmd, &opts.IOMMU)
	cmd.Flags().IntVar(&opts.CPUs, "cpus", 4, "QEMU virtual CPU count (1..256)")
	cmd.Flags().StringVar(&opts.Display, "display", "none", "QEMU display backend")
	cmd.Flags().StringVar(&opts.GraphicsProfile, "graphics", "2d", "QEMU graphics device: 2d or virgl")
	cmd.Flags().StringVar(&opts.InputProfile, "input-profile", "keyboard-mouse", "QEMU input devices: keyboard-mouse, keyboard-tablet, mouse-keyboard, or usb-hid")
	cmd.Flags().StringArrayVar(&opts.ScreendumpCheck, "screendump-check", nil, "capture at MARKER and require MARKER@X,Y,W,H=#RRGGBB[:TOLERANCE]; repeatable")
	cmd.Flags().StringVar(&opts.ScreendumpDevice, "screendump-device", "pachagpu", "QEMU display device id captured by screendump")
	cmd.Flags().StringArrayVar(&opts.InputSendEvent, "input-send-event", nil, "inject QMP input at MARKER using MARKER@key:a=down,rel:x=4; add repeat/interval metadata and separate patterns with ';' to alternate reports; repeatable")
	cmd.Flags().StringArrayVar(&opts.ExtraArgs, "qemu-arg", nil, "append one raw QEMU argument; extra -drive image paths are not auto-locked")
	return cmd
}

func runSmokeTest(ctx *context, timeout time.Duration, marker string, noKVM bool, prepare bool) error {
	if prepare {
		if err := runBootPrepare(ctx); err != nil {
			return err
		}
	}
	ui.Task("test:smoke")
	result, err := qemu.Smoke(ctx.workspace, qemu.SmokeOptions{
		Timeout:  timeout,
		NoKVM:    noKVM,
		Marker:   marker,
		Progress: ui.NewProgressReporter(),
	})
	state := "passed"
	if err != nil {
		state = "failed"
	}
	ui.KeyValues("Smoke", [][2]string{
		{"state", state},
		{"marker", result.Marker},
		{"timeout", result.Timeout.String()},
		{"serial", ctx.workspace.Rel(result.Serial)},
		{"qemu log", ctx.workspace.Rel(result.Log)},
	})
	if err != nil {
		return err
	}
	return nil
}

func runBootPrepare(ctx *context) error {
	ui.Task("build:kernel")
	kernel, err := buildsys.BuildKernel(ctx.workspace, buildsys.KernelOptions{Progress: ui.NewProgressReporter()})
	if err != nil {
		return err
	}
	ui.KeyValues("Kernel", [][2]string{
		{"state", kernelResultState(kernel)},
		{"output", ctx.workspace.Rel(kernel.Output)},
	})

	ui.Task("build:userland")
	userland, err := buildsys.BuildUserland(ctx.workspace, buildsys.UserlandOptions{Progress: ui.NewProgressReporter()})
	if err != nil {
		return err
	}
	printUserland(userland)
	if err := runRootfsSync(ctx, userland, false); err != nil {
		return err
	}
	return runBootfsSync(ctx, false)
}

func buildKernelCommand(ctx *context) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "kernel",
		Short: "Build kernel EFI artifact",
		RunE: func(cmd *cobra.Command, args []string) error {
			ui.Task("build:kernel")
			result, err := buildsys.BuildKernel(ctx.workspace, buildsys.KernelOptions{Progress: ui.NewProgressReporter()})
			if err != nil {
				return err
			}
			ui.KeyValues("Kernel", [][2]string{
				{"step", result.Step},
				{"dir", ctx.workspace.Kernel.Dir},
				{"state", kernelResultState(result)},
				{"output", ctx.workspace.Rel(result.Output)},
			})
			return nil
		},
	}
	return cmd
}

func buildUserlandCommand(ctx *context) *cobra.Command {
	var force bool
	var noRootfs bool
	cmd := &cobra.Command{
		Use:   "userland [app ...]",
		Short: "Build userland artifacts and sync rootfs",
		Args:  cobra.ArbitraryArgs,
		RunE: func(cmd *cobra.Command, args []string) error {
			ui.Task("build:userland")
			result, err := buildsys.BuildUserland(ctx.workspace, buildsys.UserlandOptions{
				AppIDs:   args,
				Force:    force,
				Progress: ui.NewProgressReporter(),
			})
			if err != nil {
				return err
			}
			printUserland(result)
			if noRootfs {
				if err := markDirtyArtifacts(ctx, result.ChangedArtifacts); err != nil {
					return err
				}
				return nil
			}
			return runRootfsSync(ctx, result, false)
		},
	}
	cmd.Flags().BoolVar(&force, "force", false, "force file source rebuild commands")
	cmd.Flags().BoolVar(&noRootfs, "no-rootfs", false, "build userland artifacts without syncing rootfs")
	return cmd
}

func genManifestsCommand(ctx *context) *cobra.Command {
	return &cobra.Command{
		Use:   "manifests",
		Short: "Generate bootfs, rootfs, and startup manifests",
		RunE: func(cmd *cobra.Command, args []string) error {
			ui.Task("gen:manifests")
			result, err := manifests.GenerateWithOptions(ctx.workspace, manifests.Options{Progress: ui.NewProgressReporter()})
			if err != nil {
				return err
			}
			ui.KeyValues("Manifests", [][2]string{
				{"bootfs", ctx.workspace.Rel(result.Outputs.Bootfs)},
				{"bootfs entries", fmt.Sprint(result.Bootfs)},
				{"rootfs", ctx.workspace.Rel(result.Outputs.Rootfs)},
				{"rootfs entries", fmt.Sprint(result.Rootfs)},
				{"startup", ctx.workspace.Rel(result.Outputs.Startup)},
				{"startup entries", fmt.Sprint(result.Startup)},
			})
			return nil
		},
	}
}

func syncRootfsCommand(ctx *context) *cobra.Command {
	var force bool
	var noBuild bool
	cmd := &cobra.Command{
		Use:   "rootfs",
		Short: "Write generated rootfs manifest to its partition (ext4/XFS/Btrfs: full rewrite, discards unmanaged files)",
		RunE: func(cmd *cobra.Command, args []string) error {
			var userland buildsys.UserlandResult
			if !noBuild {
				ui.Task("build:userland")
				result, err := buildsys.BuildUserland(ctx.workspace, buildsys.UserlandOptions{Progress: ui.NewProgressReporter()})
				if err != nil {
					return err
				}
				printUserland(result)
				userland = result
			}
			return runRootfsSyncWithOptions(ctx, userland, force)
		},
	}
	cmd.Flags().BoolVar(&force, "force", false, "force rootfs rewrite even when fingerprint is unchanged")
	cmd.Flags().BoolVar(&noBuild, "no-build", false, "sync rootfs from existing artifacts without building userland")
	return cmd
}

func syncBootfsCommand(ctx *context) *cobra.Command {
	var force bool
	var noBuild bool
	cmd := &cobra.Command{
		Use:   "bootfs",
		Short: "Build BOOTFS.IMG and sync the EFI system partition",
		RunE: func(cmd *cobra.Command, args []string) error {
			if !noBuild {
				ui.Task("build:userland")
				userland, err := buildsys.BuildUserland(ctx.workspace, buildsys.UserlandOptions{Progress: ui.NewProgressReporter()})
				if err != nil {
					return err
				}
				printUserland(userland)
			}
			return runBootfsSync(ctx, force)
		},
	}
	cmd.Flags().BoolVar(&force, "force", false, "force ESP rewrite even when fingerprint is unchanged")
	cmd.Flags().BoolVar(&noBuild, "no-build", false, "sync bootfs from existing artifacts without building userland")
	return cmd
}

func printUserland(result buildsys.UserlandResult) {
	rows := [][2]string{
		{"rebuilt sources", fmt.Sprint(result.RebuiltSources)},
		{"copied artifacts", fmt.Sprint(result.CopiedArtifacts)},
		{"reused artifacts", fmt.Sprint(result.ReusedArtifacts)},
		{"changed dirs", fmt.Sprint(result.DirectoryArtifactsChanged)},
		{"skipped apps", fmt.Sprint(result.SkippedApps)},
	}
	if len(result.RebuiltApps) > 0 {
		rows = append(rows, [2]string{"rebuilt apps", strings.Join(result.RebuiltApps, ", ")})
	}
	ui.KeyValues("Userland", rows)
}

func kernelResultState(result buildsys.KernelResult) string {
	if result.Changed {
		return "rebuilt"
	}
	return "unchanged"
}

func runRootfsSync(ctx *context, userland buildsys.UserlandResult, force bool) error {
	return runRootfsSyncWithOptions(ctx, userland, force)
}

func runRootfsSyncWithOptions(ctx *context, userland buildsys.UserlandResult, force bool) error {
	ui.Task("init:disk")
	disk, err := diskimage.EnsureWithOptions(ctx.workspace, diskimage.Options{Progress: ui.NewProgressReporter()})
	if err != nil {
		return err
	}
	diskState := "exists"
	if disk.Created {
		diskState = "created"
	}
	ui.KeyValues("Disk", [][2]string{
		{"state", diskState},
		{"image", ctx.workspace.Rel(disk.Path)},
		{"size", fmt.Sprintf("%d MiB", disk.SizeMiB)},
		{"partitions", fmt.Sprint(disk.Partitions)},
	})

	ui.Task("gen:manifests")
	if err := markDirtyArtifacts(ctx, userland.ChangedArtifacts); err != nil {
		return err
	}
	changedSources, err := dirtyArtifacts(ctx)
	if err != nil {
		return err
	}
	rootfsForce := force
	generated, err := generateOrReuseManifests(ctx, force)
	if err != nil {
		return err
	}
	manifestState := "generated"
	if generated.Cached {
		manifestState = "up-to-date"
	}
	ui.KeyValues("Manifests", [][2]string{
		{"state", manifestState},
		{"rootfs", ctx.workspace.Rel(generated.Outputs.Rootfs)},
		{"rootfs entries", fmt.Sprint(generated.Rootfs)},
	})

	ui.Task("sync:rootfs")
	result, err := rootsync.SyncRootfs(ctx.workspace, generated.Outputs.Rootfs, rootsync.Options{
		Force:          rootfsForce,
		Full:           force,
		ChangedSources: changedSources,
		Progress:       ui.NewProgressReporter(),
	})
	if err != nil {
		return err
	}
	if err := clearDirtyArtifacts(ctx); err != nil {
		return err
	}
	state := "synced"
	if result.Skipped {
		state = "up-to-date"
	}
	ui.KeyValues("Rootfs", [][2]string{
		{"state", state},
		{"disk", ctx.workspace.Rel(result.Disk)},
		{"partition", fmt.Sprint(result.Partition)},
		{"filesystem", dash(result.Filesystem)},
		{"files", fmt.Sprint(result.Files)},
		{"dirs", fmt.Sprint(result.Dirs)},
		{"updated files", fmt.Sprint(result.Updated)},
		{"bytes", fmt.Sprint(result.Bytes)},
		{"clusters", fmt.Sprint(result.Clusters)},
	})
	return nil
}

func runBootfsSync(ctx *context, force bool) error {
	ui.Task("init:disk")
	disk, err := diskimage.EnsureWithOptions(ctx.workspace, diskimage.Options{Progress: ui.NewProgressReporter()})
	if err != nil {
		return err
	}
	diskState := "exists"
	if disk.Created {
		diskState = "created"
	}
	ui.KeyValues("Disk", [][2]string{
		{"state", diskState},
		{"image", ctx.workspace.Rel(disk.Path)},
		{"size", fmt.Sprintf("%d MiB", disk.SizeMiB)},
		{"partitions", fmt.Sprint(disk.Partitions)},
	})

	ui.Task("gen:manifests")
	generated, err := generateOrReuseManifests(ctx, force)
	if err != nil {
		return err
	}
	manifestState := "generated"
	if generated.Cached {
		manifestState = "up-to-date"
	}
	ui.KeyValues("Manifests", [][2]string{
		{"state", manifestState},
		{"bootfs", ctx.workspace.Rel(generated.Outputs.Bootfs)},
		{"bootfs entries", fmt.Sprint(generated.Bootfs)},
	})

	ui.Task("build:bootfs")
	bootfsPath := ctx.workspace.Path(ctx.workspace.Artifacts, "BOOTFS.IMG")
	image, err := bootfs.BuildImageWithOptions(generated.Outputs.Bootfs, bootfsPath, bootfsOptions(ctx, true))
	if err != nil {
		return err
	}
	imageState := "built"
	if image.Skipped {
		imageState = "up-to-date"
	}
	ui.KeyValues("Bootfs", [][2]string{
		{"state", imageState},
		{"image", ctx.workspace.Rel(image.Path)},
		{"entries", fmt.Sprint(image.Entries)},
		{"bytes", fmt.Sprint(image.Bytes)},
	})

	if err := syncBootfsToLimineImage(ctx, image.Path); err != nil {
		return err
	}

	return nil
}

func syncBootfsToLimineImage(ctx *context, bootfsPath string) error {
	liminePath := ctx.workspace.Path(ctx.workspace.Artifacts, "limine-boot.img")
	if _, err := os.Stat(liminePath); err != nil {
		if os.IsNotExist(err) {
			ui.KeyValues("Limine image", [][2]string{
				{"state", "skipped"},
				{"reason", "limine image missing"},
			})
			return nil
		}
		return err
	}
	initApp, ok := bootInitApp(ctx)
	if !ok {
		return fmt.Errorf("missing enabled boot app")
	}
	ui.Task("build:limine-image")
	// Rebuilding through the image builder keeps the staged loose boot files
	// and the input record consistent with the image; it is skipped when
	// nothing changed.
	result, err := bootloaderlimine.BuildImageWithOptions(ctx.workspace, bootloaderlimine.Inputs{
		KernelELF:   buildsys.KernelOutputPath(ctx.workspace, ctx.workspace.Kernel.Step),
		InitELF:     ctx.workspace.ArtifactPath(initApp),
		BootfsImage: bootfsPath,
	}, bootloaderlimine.Options{ImagePath: liminePath, Progress: ui.NewProgressReporter()})
	if err != nil {
		return err
	}
	ui.KeyValues("Limine image", [][2]string{
		{"state", limineImageState(result)},
		{"image", ctx.workspace.Rel(result.Image)},
		{"bootfs", ctx.workspace.Rel(bootfsPath)},
	})
	return nil
}

func limineImageState(result bootloaderlimine.Result) string {
	if result.Skipped {
		return "up-to-date"
	}
	return "built"
}

func runExternal(name string, args ...string) error {
	cmd := exec.Command(name, args...)
	var combined bytes.Buffer
	cmd.Stdout = &combined
	cmd.Stderr = &combined
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("%s %s failed: %w\n%s", name, strings.Join(args, " "), err, combined.String())
	}
	return nil
}

func bootInitApp(ctx *context) (config.App, bool) {
	for _, app := range ctx.workspace.Apps() {
		if app.Role == "boot" && !ctx.workspace.Skipped(app) {
			return app, true
		}
	}
	return config.App{}, false
}

func generateOrReuseManifests(ctx *context, force bool) (manifests.Result, error) {
	if !force {
		if result, ok, err := manifests.ExistingIfFreshWithOptions(ctx.workspace, manifests.Options{Progress: ui.NewProgressReporter()}); err != nil {
			return manifests.Result{}, err
		} else if ok {
			return result, nil
		}
	}
	return manifests.GenerateWithOptions(ctx.workspace, manifests.Options{Progress: ui.NewProgressReporter()})
}

func dirtyArtifactsPath(ctx *context) string {
	return ctx.workspace.Path(ctx.workspace.State, "dirty-artifacts.txt")
}

func markDirtyArtifacts(ctx *context, paths []string) error {
	if len(paths) == 0 {
		return nil
	}
	existing, err := dirtyArtifacts(ctx)
	if err != nil {
		return err
	}
	seen := map[string]bool{}
	for _, path := range existing {
		seen[path] = true
	}
	for _, path := range paths {
		if path == "" {
			continue
		}
		abs, err := filepath.Abs(path)
		if err != nil {
			return err
		}
		seen[filepath.Clean(abs)] = true
	}
	out := make([]string, 0, len(seen))
	for path := range seen {
		out = append(out, path)
	}
	sort.Strings(out)
	if err := os.MkdirAll(filepath.Dir(dirtyArtifactsPath(ctx)), 0o755); err != nil {
		return err
	}
	return os.WriteFile(dirtyArtifactsPath(ctx), []byte(strings.Join(out, "\n")+"\n"), 0o644)
}

func dirtyArtifacts(ctx *context) ([]string, error) {
	data, err := os.ReadFile(dirtyArtifactsPath(ctx))
	if os.IsNotExist(err) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var out []string
	seen := map[string]bool{}
	for _, line := range strings.Split(string(data), "\n") {
		path := strings.TrimSpace(line)
		if path == "" || seen[path] {
			continue
		}
		seen[path] = true
		out = append(out, path)
	}
	sort.Strings(out)
	return out, nil
}

func clearDirtyArtifacts(ctx *context) error {
	err := os.Remove(dirtyArtifactsPath(ctx))
	if os.IsNotExist(err) {
		return nil
	}
	return err
}

func firstNonEmpty(values ...string) string {
	for _, value := range values {
		if value != "" {
			return value
		}
	}
	return ""
}

func qemuCommandLine(args []string) string {
	if len(args) == 0 {
		return ""
	}
	out := ""
	for i, arg := range args {
		if i > 0 {
			out += " "
		}
		if arg == "" || containsShellSpecial(arg) {
			out += "'" + strings.ReplaceAll(arg, "'", "'\\''") + "'"
		} else {
			out += arg
		}
	}
	return out
}

func containsShellSpecial(value string) bool {
	for _, ch := range value {
		if ch == ' ' || ch == '\t' || ch == '\n' || ch == '\'' || ch == '"' || ch == '$' || ch == '&' || ch == ';' || ch == '(' || ch == ')' || ch == '<' || ch == '>' || ch == '|' {
			return true
		}
	}
	return false
}

func addFreshnessFlags(cmd *cobra.Command, only *[]string, requireFresh *bool) {
	cmd.Flags().StringArrayVar(only, "only", nil, "with --prepare, rebuild only these stages: kernel, userland, userland:<app>[,<app>...] (repeatable); packaging always runs")
	cmd.Flags().BoolVar(requireFresh, "require-fresh", false, "refuse to boot when any boot input is stale")
}
