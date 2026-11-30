package cli

import (
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"capabilityos/pack/internal/config"
	"capabilityos/pack/internal/qemu"
)

func TestBuildAllRecordsChangesWithoutSyncingRootfs(t *testing.T) {
	root := t.TempDir()
	write := func(name, data string, mode os.FileMode) {
		t.Helper()
		path := filepath.Join(root, name)
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(data), mode); err != nil {
			t.Fatal(err)
		}
	}
	write("bin/zig", "#!/bin/sh\ntest -s zig-out/bin/limine/pacha-kernel.elf\n", 0o755)
	t.Setenv("PATH", filepath.Join(root, "bin")+":"+os.Getenv("PATH"))
	write("kernel/zig-out/bin/limine/pacha-kernel.elf", "kernel", 0o644)
	write("demo.elf", "userland", 0o644)
	write("pack/pack.yaml", "schema: 1\ndisk:\n  image: .artifacts/disk.img\napps:\n  demo:\n    file: demo.elf\n", 0o644)
	workspace, err := config.Load(root)
	if err != nil {
		t.Fatal(err)
	}
	write(workspace.Disk.Image, "existing guest disk", 0o644)
	ctx := &context{root: root, workspace: workspace}
	if err := buildAllCommand(ctx).Execute(); err != nil {
		t.Fatal(err)
	}
	paths, err := dirtyArtifacts(ctx)
	app, _ := workspace.App("demo")
	if err != nil || !reflect.DeepEqual(paths, []string{workspace.ArtifactPath(app)}) {
		t.Fatalf("dirty artifacts = %v, err = %v", paths, err)
	}
	disk, err := os.ReadFile(workspace.Path(workspace.Disk.Image))
	if err != nil || string(disk) != "existing guest disk" {
		t.Fatalf("existing disk = %q, err = %v", disk, err)
	}
}

func TestParseOnlySelectsStages(t *testing.T) {
	for _, tc := range []struct {
		values []string
		want   prepareSelection
	}{
		{nil, prepareSelection{Kernel: true, Userland: true}},
		{[]string{"kernel"}, prepareSelection{Kernel: true}},
		{[]string{"userland"}, prepareSelection{Userland: true}},
		{[]string{"userland:filed,gpud_core", "userland:filed", "kernel"}, prepareSelection{Kernel: true, Userland: true, Apps: []string{"filed", "gpud_core"}}},
		{[]string{"userland:filed", "userland"}, prepareSelection{Userland: true}},
	} {
		got, err := parseOnly(tc.values)
		if err != nil {
			t.Fatalf("%v: %v", tc.values, err)
		}
		if !reflect.DeepEqual(got, tc.want) {
			t.Fatalf("%v: got %+v want %+v", tc.values, got, tc.want)
		}
	}
	for _, values := range [][]string{{"rootfs"}, {"userland:"}, {"userland:a,,b"}, {"userland", "userland:a"}} {
		if _, err := parseOnly(values); err == nil {
			t.Fatalf("%v accepted", values)
		}
	}
}

func TestOnlyRequiresPrepare(t *testing.T) {
	err := prepareOrCheckBoot(&context{}, &qemu.Options{}, false, []string{"kernel"}, false)
	if err == nil || !strings.Contains(err.Error(), "--prepare") {
		t.Fatalf("err = %v", err)
	}
}

func TestStrictFreshnessRefusesToBoot(t *testing.T) {
	issues := []freshnessIssue{{"kernel", "kernel input changed: src/main.zig"}}
	if err := reportFreshness(issues, false, "hint"); err != nil {
		t.Fatal(err)
	}
	if err := reportFreshness(issues, true, "hint"); err == nil {
		t.Fatal("strict mode booted a stale image")
	}
	if err := reportFreshness(nil, true, "hint"); err != nil {
		t.Fatal(err)
	}
}
