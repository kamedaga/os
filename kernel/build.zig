const std = @import("std");

const core = &.{
    "core/dma.c",
    "core/device.c",
    "core/device_irq.c",
    "core/entry.c",
    "core/sys_platform.c",
    "core/user_copy.c",
    "core/sys_resources.c",
    "core/sys_channels.c",
    "core/sys_vm.c",
    "core/sys_execution.c",
    "core/sys_wait.c",
    "core/parallel.c",
    "core/lock.c",
    "core/channel.c",
    "core/ipc.c",
    "core/io.c",
    "core/futex.c",
    "core/space.c",
    "core/fault.c",
    "core/aliases.c",
    "core/shared_memory.c",
    "core/pager.c",
    "core/buddy.c",
    "core/slab.c",
    "core/pages.c",
    "core/object.c",
    "core/factory.c",
    "core/fd.c",
    "core/task.c",
    "core/thread.c",
    "core/signal_queue.c",
    "core/wait.c",
    "core/runqueue.c",
    "core/sched.c",
    "core/timer.c",
};

pub fn build(b: *std.Build) void {
    addKernel(b);
    const target = b.resolveTargetQuery(.{ .cpu_arch = .x86_64, .os_tag = .freestanding });
    const lib = b.addLibrary(.{
        .name = "pacha_core",
        .root_module = b.createModule(.{
            .root_source_file = b.path("platform/kernel.zig"),
            .target = target,
            .optimize = .ReleaseSafe,
            .red_zone = false,
        }),
    });
    lib.root_module.addIncludePath(b.path("../abi/include"));
    lib.root_module.addCSourceFiles(.{
        .files = core,
        .flags = &.{ "-std=c11", "-ffreestanding", "-fno-stack-protector", "-mgeneral-regs-only", "-Wall", "-Wextra", "-Werror" },
    });
    const install = b.addInstallArtifact(lib, .{});
    b.getInstallStep().dependOn(&install.step);
    b.step("core", "Build the freestanding kernel core").dependOn(&install.step);

    const tests = b.addExecutable(.{
        .name = "core_tests",
        .root_module = b.createModule(.{
            .target = b.graph.host,
            .optimize = .Debug,
            .link_libc = true,
        }),
    });
    const paging = b.addObject(.{
        .name = "paging",
        .root_module = b.createModule(.{
            .root_source_file = b.path("platform/kernel.zig"),
            .target = b.graph.host,
            .optimize = .ReleaseFast,
        }),
    });
    paging.root_module.addIncludePath(b.path("../abi/include"));
    tests.root_module.addObject(paging);
    tests.root_module.addIncludePath(b.path("core"));
    const flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror" };
    tests.root_module.addCSourceFiles(.{ .files = core, .flags = flags });
    tests.root_module.addCSourceFiles(.{
        .files = &.{ "tests/syscall.c", "tests/device.c", "tests/parallel.c", "tests/channel_races.c", "tests/channels.c", "tests/resources.c", "tests/execution.c", "tests/orders.c", "tests/memory.c", "tests/pager.c", "tests/vm_model.c" },
        .flags = flags,
    });
    const run = b.addRunArtifact(tests);

    const test_step = b.step("test", "Run host tests for the core and boot memory map");
    test_step.dependOn(&run.step);
    if (b.graph.host.result.cpu.arch == .x86_64) {
        inline for (.{ "iommu", "remap", "pci_isolation", "pci_bar", "log", "clock" }) |part| {
            const hardware = b.addExecutable(.{
                .name = part ++ "_tests",
                .root_module = b.createModule(.{
                    .target = b.graph.host,
                    .optimize = .Debug,
                    .link_libc = true,
                }),
            });
            hardware.root_module.addIncludePath(b.path("core"));
            hardware.root_module.addIncludePath(b.path("platform/x86_64"));
            hardware.root_module.addCSourceFiles(.{
                .files = &.{ "tests/x86/" ++ part ++ ".c", "platform/x86_64/" ++ part ++ ".c" },
                .flags = flags,
            });
            test_step.dependOn(&b.addRunArtifact(hardware).step);
        }
    }

    const tables = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("platform/acpi.zig"),
        .target = b.graph.host,
    }) });
    tables.root_module.addAnonymousImport("firmware", .{ .root_source_file = b.path("tests/firmware.zig") });
    test_step.dependOn(&b.addRunArtifact(tables).step);

    const log = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("platform/log.zig"),
        .target = b.graph.host,
    }) });
    log.root_module.addAnonymousImport("serial", .{ .root_source_file = b.path("src/serial.zig") });
    test_step.dependOn(&b.addRunArtifact(log).step);
}

// 割込み入口が退避するのは汎用レジスタだけなので、カーネルではSIMDを使用しない。
fn addKernel(b: *std.Build) void {
    const target = b.resolveTargetQuery(.{
        .cpu_arch = .x86_64,
        .os_tag = .freestanding,
        .cpu_features_sub = std.Target.x86.featureSet(&.{ .mmx, .sse, .sse2, .avx, .avx2 }),
        .cpu_features_add = std.Target.x86.featureSet(&.{.soft_float}),
    });
    const probe = b.option(bool, "boot-test", "Run the boot exception probes") orelse false;
    const smoke = b.option(bool, "smoke", "Boot the Ring 3 test suite") orelse false;
    const options = b.addOptions();
    options.addOption(bool, "probe", probe);
    options.addOption(bool, "smoke", smoke);
    const module = b.createModule(.{
        .root_source_file = b.path("platform/boot.zig"),
        .target = target,
        .optimize = .ReleaseSafe,
        .code_model = .kernel,
        .red_zone = false,
        .stack_protector = false,
        .omit_frame_pointer = false,
        .pic = false,
        .strip = false,
    });
    module.addOptions("boot_options", options);
    if (!probe) module.addAnonymousImport("initial", .{ .root_source_file = userImage(b, smoke) });
    module.addAnonymousImport("limine", .{ .root_source_file = b.path("../bootloader/limine/protocol.zig") });
    module.addAnonymousImport("serial", .{ .root_source_file = b.path("src/serial.zig") });
    module.addIncludePath(b.path("core"));
    module.addIncludePath(b.path("../abi/include"));
    const flags = &.{ "-std=c11", "-ffreestanding", "-fno-stack-protector", "-mgeneral-regs-only", "-mcmodel=kernel", "-Wall", "-Wextra", "-Werror" };
    module.addCSourceFiles(.{ .files = core, .flags = flags });
    module.addCSourceFiles(.{ .root = b.path("platform"), .files = &.{
        "x86_64/iommu.c",         "x86_64/amd_iommu.c",
        "x86_64/pci_isolation.c", "x86_64/pci.c",
        "x86_64/pci_bar.c",       "x86_64/pci_irq.c",
        "x86_64/exec.c",          "x86_64/signals.c",
        "x86_64/clock.c",         "x86_64/log.c",
        "x86_64/system.c",        "x86_64/remap.c",
        "bootstrap.c",            "x86_64/user.c",
        "x86_64/apic.c",          "x86_64/smp.c",
        "x86_64/wake.c",          "x86_64/tlb.c",
        "x86_64/schedule.c",
    }, .flags = flags });
    if (probe) module.addCSourceFile(.{ .file = b.path("tests/boot/probe.c"), .flags = flags });
    module.addAssemblyFile(b.path("platform/x86_64/entry.S"));
    const exe = b.addExecutable(.{ .name = if (probe) "probe.elf" else "kernel.elf", .root_module = module, .use_llvm = true });
    exe.setLinkerScript(b.path("../bootloader/limine/kernel.ld"));
    const install = b.addInstallArtifact(exe, .{});
    b.step("kernel", "Build the standalone Limine kernel").dependOn(&install.step);
}

// 初期プログラムは専用のアドレスで独立リンクし、カーネルのシンボルを参照させない。
fn userImage(b: *std.Build, smoke: bool) std.Build.LazyPath {
    const module = b.createModule(.{
        .root_source_file = if (smoke) null else b.path("../userland/seed0boot/native/image.zig"),
        .target = b.resolveTargetQuery(.{ .cpu_arch = .x86_64, .os_tag = .freestanding }),
        .optimize = .ReleaseSmall,
        .pic = false,
        .stack_protector = false,
    });
    module.addIncludePath(b.path("../abi/include"));
    const stress = b.option(u32, "stress-rounds", "IPC and VM stress rounds per CPU") orelse 0;
    if (stress != 0) {
        if (!smoke) @panic("Stress tests require -Dsmoke=true");
        module.addCMacro("STRESS_ROUNDS", b.fmt("{d}u", .{stress}));
    }
    const power = b.option(enum { off, reboot }, "power-test", "Request power transition from test userland");
    if (power) |action| {
        if (!smoke) @panic("Power tests require -Dsmoke=true");
        module.addCMacro("POWER_TEST", if (action == .off) "PACHA_POWEROFF" else "PACHA_REBOOT");
    }
    if (!smoke) {
        const flags = &.{ "-std=c11", "-ffreestanding", "-fno-stack-protector", "-Wall", "-Wextra", "-Werror" };
        const service = b.createModule(.{
            .target = module.resolved_target.?,
            .optimize = .ReleaseSmall,
            .strip = true,
            .pic = false,
            .stack_protector = false,
        });
        service.addIncludePath(b.path("../abi/include"));
        service.addIncludePath(b.path("../userland/seed0boot/native"));
        service.addCSourceFile(.{ .file = b.path("../userland/logd/native/main.c"), .flags = flags });
        const logd = b.addExecutable(.{ .name = "logd", .root_module = service });
        module.addAnonymousImport("service", .{ .root_source_file = logd.getEmittedBin() });
        module.addCSourceFiles(.{ .root = b.path("../userland/seed0boot/native"), .files = &.{ "main.c", "elf.c" }, .flags = flags });
    } else module.addCSourceFiles(.{ .root = b.path("../userland/boot_smoke"), .files = &.{ "main.c", "runtime.c", "pager.c", "smp.c", "device.c", "dma.c" }, .flags = &.{
        "-std=c11", "-ffreestanding", "-fno-stack-protector", "-Wall", "-Wextra", "-Werror",
    } });
    const exe = b.addExecutable(.{ .name = "initial", .root_module = module });
    exe.setLinkerScript(b.path("../userland/boot_smoke/image.ld"));
    const binary = b.addObjCopy(exe.getEmittedBin(), .{ .format = .bin, .only_section = ".image" });
    return binary.getOutput();
}
