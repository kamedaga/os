const std = @import("std");

fn addVerifiedSchedulerHostObject(
    b: *std.Build,
    mod: *std.Build.Module,
    source: []const u8,
    basename: []const u8,
) void {
    const clang_path = freestandingClang(b);
    const clang = b.addSystemCommand(&.{
        clang_path,
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-O2",
        "-g0",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I../verified/scheduling/include",
        "-c",
        source,
        "-o",
    });
    clang.addFileInput(b.path(source));
    clang.addFileInput(b.path("../verified/scheduling/include/pacha_eevdf.h"));
    const object = clang.addOutputFileArg(basename);
    mod.addObjectFile(object);
}

fn addVerifiedSchedulerElfObject(
    b: *std.Build,
    mod: *std.Build.Module,
    source: []const u8,
    basename: []const u8,
    checked: bool,
) void {
    const clang_path = freestandingClang(b);
    const clang = b.addSystemCommand(&.{
        clang_path,
        "-target",
        "x86_64-unknown-none-elf",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-fno-exceptions",
        "-mno-red-zone",
        "-mgeneral-regs-only",
        "-O2",
        "-g0",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-I../verified/scheduling/include",
        "-c",
        source,
        "-o",
    });
    clang.addFileInput(b.path(source));
    clang.addFileInput(b.path("../verified/scheduling/include/pacha_eevdf.h"));
    const object = clang.addOutputFileArg(basename);
    clang.addArg(if (checked) "-DPACHA_EEVDF_CHECKED=1" else "-DPACHA_EEVDF_CHECKED=0");
    mod.addObjectFile(object);
    const memory = b.addSystemCommand(&.{
        clang_path,     "-target",              "x86_64-unknown-none-elf", "-ffreestanding",
        "-fno-builtin", "-fno-stack-protector", "-mno-red-zone",           "-mgeneral-regs-only",
        "-O2",          "-Wall",                "-Wextra",                 "-Werror",
        "-c",
    });
    memory.addFileArg(b.path("src/arch/x86_64/memory.c"));
    memory.addArg("-o");
    mod.addObjectFile(memory.addOutputFileArg("kernel_memory.o"));
}

fn freestandingClang(b: *std.Build) []const u8 {
    return b.graph.environ_map.get("CAPOS_UNWRAPPED_CLANG") orelse
        (b.graph.environ_map.get("CAPOS_FREESTANDING_CC") orelse "clang");
}

fn addHostTestCommand(b: *std.Build, argv: []const []const u8) *std.Build.Step.Run {
    const run = b.addSystemCommand(argv);
    // Inherited stdio takes Zig's global stderr lock for the whole command.
    // Capture diagnostics so independent checks can overlap, but always rerun:
    // these scripts inspect sources beyond their explicitly declared inputs.
    run.expectExitCode(0);
    run.has_side_effects = true;
    return run;
}

pub fn build(b: *std.Build) void {
    const scheduler_test_filter = b.option([]const u8, "scheduler-test-filter", "Select scheduler host regressions");
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});
    const limine_target = b.resolveTargetQuery(.{
        .cpu_arch = .x86_64,
        .os_tag = .freestanding,
        .abi = .none,
        // Live-XState IPC shares locks/scheduler callbacks with the rest of
        // the kernel. Restrict all linked code, then audit the final ELF so
        // indirect calls and compiler-generated copies cannot evade the gate.
        .cpu_features_sub = std.Target.x86.featureSet(&.{ .mmx, .sse, .sse2, .avx, .avx2 }),
        .cpu_features_add = std.Target.x86.featureSet(&.{.soft_float}),
    });
    const kernel_abi_root_mod = b.createModule(.{
        .root_source_file = b.path("abi/kernel_abi_root.zig"),
    });
    const kernel_mod = b.createModule(.{
        .root_source_file = b.path("src/kernel.zig"),
        .target = target,
        .optimize = optimize,
    });
    kernel_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, kernel_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf.o");

    const test_mod = b.createModule(.{
        .root_source_file = b.path("../tests/kernel_state.zig"),
        .target = target,
        .optimize = optimize,
    });
    const state_test_options = b.addOptions();
    state_test_options.addOption([]const u8, "artifact_dir", b.getInstallPath(.prefix, "test-artifacts/vma-cut-oracle"));
    test_mod.addOptions("state_test_options", state_test_options);
    test_mod.addImport("kernel", kernel_mod);
    test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const unit_tests = b.addTest(.{
        .filters = if (b.option([]const u8, "state-test-filter", "Select a kernel state lifecycle test")) |filter| &.{filter} else &.{},
        .root_module = test_mod,
    });
    unit_tests.stack_size = 512 * 1024 * 1024;

    const run_unit_tests = b.addRunArtifact(unit_tests);
    const test_step = b.step("test", "Run kernel unit tests");
    const physical_fixture_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/physical_access_fixture_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    const physical_fixture_run = b.addRunArtifact(physical_fixture_tests);
    test_step.dependOn(&physical_fixture_run.step);
    b.step("test-physical-fixture", "Test sparse physical backing isolation and first-touch publication").dependOn(&physical_fixture_run.step);
    const memory_test = addHostTestCommand(b, &.{"bash"});
    memory_test.addFileArg(b.path("../tests/run-kernel-memory-unit.sh"));
    test_step.dependOn(&memory_test.step);
    test_step.dependOn(&run_unit_tests.step);
    const tlb_protocol_test = addHostTestCommand(b, &.{"python3"});
    tlb_protocol_test.addFileArg(b.path("../tests/test_tlb_lazy_protocol.py"));
    test_step.dependOn(&tlb_protocol_test.step);
    b.step("test-state", "Run kernel state lifecycle tests").dependOn(&run_unit_tests.step);

    const address_boundary_check = addHostTestCommand(b, &.{"python3"});
    address_boundary_check.addFileArg(b.path("../tests/check_kernel_address_boundaries.py"));
    address_boundary_check.addArg(b.graph.zig_exe);
    test_step.dependOn(&address_boundary_check.step);
    const boundary_source_tests = addHostTestCommand(b, &.{ "python3", "-m", "unittest", "discover", "-s" });
    boundary_source_tests.addDirectoryArg(b.path("../tests"));
    boundary_source_tests.addArgs(&.{ "-p", "test_kernel_boundary_source.py" });
    test_step.dependOn(&boundary_source_tests.step);
    const ipc_register_check = addHostTestCommand(b, &.{"python3"});
    ipc_register_check.addFileArg(b.path("../tests/check_ipc_register_abi.py"));
    test_step.dependOn(&ipc_register_check.step);
    const wait_boundary_check = addHostTestCommand(b, &.{"python3"});
    wait_boundary_check.addFileArg(b.path("../tests/check_uninterruptible_wait_contract.py"));
    test_step.dependOn(&wait_boundary_check.step);
    const storage_boundary_check = addHostTestCommand(b, &.{"python3"});
    storage_boundary_check.addFileArg(b.path("../tests/check_kernel_storage_boundaries.py"));
    test_step.dependOn(&storage_boundary_check.step);
    const ipc_cost_boundary_check = addHostTestCommand(b, &.{"python3"});
    ipc_cost_boundary_check.addFileArg(b.path("../tests/check_ipc_fast_cost_boundaries.py"));
    test_step.dependOn(&ipc_cost_boundary_check.step);
    const ipc_endpoint_boundary_check = addHostTestCommand(b, &.{"python3"});
    ipc_endpoint_boundary_check.addFileArg(b.path("../tests/check_ipc_endpoint_boundaries.py"));
    test_step.dependOn(&ipc_endpoint_boundary_check.step);
    const fd_capability_boundary_check = addHostTestCommand(b, &.{"python3"});
    fd_capability_boundary_check.addFileArg(b.path("../tests/check_fd_capability_boundaries.py"));
    test_step.dependOn(&fd_capability_boundary_check.step);
    const scratch_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/boot/boot_scratch.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    test_step.dependOn(&b.addRunArtifact(scratch_tests).step);
    const staged_page_mod = b.createModule(.{
        .root_source_file = b.path("src/boot_resource_pages_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    });
    staged_page_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const staged_page_tests = b.addTest(.{ .root_module = staged_page_mod, .filters = &.{"staged page"} });
    test_step.dependOn(&b.addRunArtifact(staged_page_tests).step);
    const free_page_list_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/free_page_list_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }), .filters = &.{"free page list"} });
    test_step.dependOn(&b.addRunArtifact(free_page_list_tests).step);
    const reference_mod = b.createModule(.{ .root_source_file = b.path("src/reference_index_test.zig"), .target = b.graph.host, .optimize = .Debug });
    reference_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const reference_run = b.addRunArtifact(b.addTest(.{ .root_module = reference_mod }));
    test_step.dependOn(&reference_run.step);
    b.step("test-reference-index", "Test reference reservations and ownership negatives").dependOn(&reference_run.step);
    const vmo_storage_mod = b.createModule(.{
        .root_source_file = b.path("src/vmo_backing_storage_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    });
    vmo_storage_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const vmo_storage_tests = b.addTest(.{ .root_module = vmo_storage_mod, .filters = &.{"VMO radix"} });
    const vmo_storage_run = b.addRunArtifact(vmo_storage_tests);
    test_step.dependOn(&vmo_storage_run.step);
    b.step("test-vmo-storage", "Test the private VMO metadata lifecycle").dependOn(&vmo_storage_run.step);
    const discard_mod = b.createModule(.{ .root_source_file = b.path("src/discard_pages_test.zig"), .target = b.graph.host, .optimize = .Debug });
    discard_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const discard_run = b.addRunArtifact(b.addTest(.{ .root_module = discard_mod, .filters = &.{"discard ownership"} }));
    test_step.dependOn(&discard_run.step);
    b.step("test-discard", "Test discarded physical-page ownership and retry").dependOn(&discard_run.step);

    const lock_profile_mod = b.createModule(.{ .root_source_file = b.path("src/lock_profile_test.zig"), .target = b.graph.host, .optimize = .Debug });
    lock_profile_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    // The checked CPU-capacity path reaches platform code; LLVM supports its
    // PKRU instructions, which the host self-hosted x86 encoder cannot emit.
    const lock_profile_run = b.addRunArtifact(b.addTest(.{ .root_module = lock_profile_mod, .use_llvm = true, .filters = &.{ "profile epoch", "histogram" } }));
    test_step.dependOn(&lock_profile_run.step);
    b.step("test-lock-profile", "Test profile epoch, attribution and distributions").dependOn(&lock_profile_run.step);
    const lock_order_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/sync/lock_order.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    test_step.dependOn(&b.addRunArtifact(lock_order_tests).step);
    const notify_wake_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/sync/notify_wake.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    test_step.dependOn(&b.addRunArtifact(notify_wake_tests).step);
    const deferred_wake_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/sync/deferred_wake.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    test_step.dependOn(&b.addRunArtifact(deferred_wake_tests).step);
    const ipc_lifetime_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/sync/ipc_lifetime.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    const ipc_lifetime_run = b.addRunArtifact(ipc_lifetime_tests);
    test_step.dependOn(&ipc_lifetime_run.step);
    b.step("test-ipc-lifetime", "Test IPC snapshot grace periods and live pins").dependOn(&ipc_lifetime_run.step);
    const bsp_cpu_identity_mod = b.createModule(.{
        .root_source_file = b.path("src/cpu_stack_identity_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    });
    bsp_cpu_identity_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const bsp_cpu_identity_tests = b.addTest(.{ .root_module = bsp_cpu_identity_mod, .filters = &.{ "BSP stack CPU identity", "BSP stack painting" } });
    const bsp_cpu_identity_run = b.addRunArtifact(bsp_cpu_identity_tests);
    test_step.dependOn(&bsp_cpu_identity_run.step);
    const g2_contract_check = addHostTestCommand(b, &.{"python3"});
    g2_contract_check.addFileArg(b.path("../tests/check_g2_content_contracts.py"));
    test_step.dependOn(&g2_contract_check.step);
    b.step("test-g2-contracts", "Check G2 runtime and boot exclusion contracts").dependOn(&g2_contract_check.step);
    const scratch_boundary_check = addHostTestCommand(b, &.{"python3"});
    scratch_boundary_check.addFileArg(b.path("../tests/check_kernel_boot_scratch_boundaries.py"));
    test_step.dependOn(&scratch_boundary_check.step);
    const scratch_snapshot_tests = addHostTestCommand(b, &.{"python3"});
    scratch_snapshot_tests.addFileArg(b.path("../tests/test_kernel_boot_scratch_snapshot.py"));
    test_step.dependOn(&scratch_snapshot_tests.step);
    const kernel_log_test_mod = b.createModule(.{
        .root_source_file = b.path("src/kernel_log.zig"),
        .target = target,
        .optimize = optimize,
    });
    kernel_log_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const kernel_log_tests = b.addTest(.{ .root_module = kernel_log_test_mod });
    test_step.dependOn(&b.addRunArtifact(kernel_log_tests).step);
    const pkru_gate_test_mod = b.createModule(.{
        .root_source_file = b.path("src/syscall_pkru_gate.zig"),
        .target = target,
        .optimize = optimize,
    });
    pkru_gate_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const pkru_gate_run = b.addRunArtifact(b.addTest(.{ .root_module = pkru_gate_test_mod }));
    test_step.dependOn(&pkru_gate_run.step);
    const pkru_gate_step = b.step("test-pkru-gate", "Run SYSCALL PKRU gate decision tests");
    pkru_gate_step.dependOn(&pkru_gate_run.step);
    const clock_copy_mod = b.createModule(.{
        .root_source_file = b.path("src/runtime_clock_copy_test.zig"),
        .target = target,
        .optimize = optimize,
    });
    clock_copy_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const clock_copy_tests = b.addTest(.{ .root_module = clock_copy_mod, .filters = &.{ "timespec copyout", "yield result", "clock read register" } });
    const run_clock_copy = b.addRunArtifact(clock_copy_tests);
    test_step.dependOn(&run_clock_copy.step);
    b.step("test-runtime-clock", "Test checked timespec copyout").dependOn(&run_clock_copy.step);
    const ipc_metric_mod = b.createModule(.{
        .root_source_file = b.path("src/ipc_metric_test.zig"),
        .target = target,
        .optimize = optimize,
    });
    ipc_metric_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, ipc_metric_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_ipc_metric.o");
    const ipc_metric_tests = b.addTest(.{ .root_module = ipc_metric_mod, .filters = &.{"principal syscall counts"} });
    const run_ipc_metric = b.addRunArtifact(ipc_metric_tests);
    test_step.dependOn(&run_ipc_metric.step);
    b.step("test-ipc-metric", "Test bounded diagnostic syscall counts").dependOn(&run_ipc_metric.step);
    const mmio_overlay_mod = b.createModule(.{
        .root_source_file = b.path("src/mmio_overlay_test.zig"),
        .target = target,
        .optimize = optimize,
    });
    mmio_overlay_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const host_vm_check_options = b.addOptions();
    host_vm_check_options.addOption(bool, "user_return_checks_enabled", false);
    mmio_overlay_mod.addOptions("kernel_lock_check_options", host_vm_check_options);
    addVerifiedSchedulerHostObject(b, mmio_overlay_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf.o");
    // Real syscall dispatch links x86 trap assembly; the self-hosted backend
    // cannot encode it. Host fixtures fail if those privileged entries execute.
    const vm_test_filter = b.option([]const u8, "vm-test-filter", "Filter native VM host tests");
    const mmio_overlay_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = if (vm_test_filter) |filter| &.{filter} else &.{ "G2", "thread identity", "MMIO overlay", "VM Hooks reject", "RAM cache source", "RAM cache preparation", "CPU membership", "MADT", "PCID zero", "private shootdown", "private user leaves", "resident roots", "both registration", "zero retention", "CPU storage preserves", "shootdown mailbox", "generated syscall", "direct syscall entry", "direct IPC kinds", "PROCESS_MAP records" }, .use_llvm = true });
    mmio_overlay_tests.stack_size = 64 * 1024 * 1024;
    const pin_lock_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{"MMIO overlay pin index actual AS K"}, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    pin_lock_tests.root_module.addImport("standard_test_runner", b.createModule(.{ .root_source_file = .{ .cwd_relative = b.pathJoin(&.{ b.graph.zig_lib_directory.path.?, "compiler/test_runner.zig" }) }, .target = target, .optimize = optimize }));
    pin_lock_tests.stack_size = 64 * 1024 * 1024;
    b.step("test-pin-locks", "Exercise pin mutations with actual K and AS lock diagnostics").dependOn(&b.addRunArtifact(pin_lock_tests).step);
    const g2_lock_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{ "G2 strict runtime ordinary copy plan preserves A", "G2 zero mixed", "G2 shared table read", "G2 zero fault all prepare" }, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    g2_lock_tests.stack_size = 64 * 1024 * 1024;
    const g2_lock_run = b.addRunArtifact(g2_lock_tests);
    test_step.dependOn(&g2_lock_run.step);
    b.step("test-g2-locks", "Run actual G2 fault plans with lock diagnostics enabled").dependOn(&g2_lock_run.step);
    const boot_lock_step = b.step("test-boot-k", "Test boot K ownership and missing-K mutation with diagnostics");
    const boot_lock_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{"boot K construction"}, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    boot_lock_tests.stack_size = 64 * 1024 * 1024;
    boot_lock_step.dependOn(&b.addRunArtifact(boot_lock_tests).step);
    const boot_no_k = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{"boot K mutation without hold"}, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    boot_no_k.stack_size = 64 * 1024 * 1024;
    const boot_no_k_check = addHostTestCommand(b, &.{"python3"});
    boot_no_k_check.addFileArg(b.path("../tests/check_shared_pte_panic.py"));
    boot_no_k_check.addArtifactArg(boot_no_k);
    boot_no_k_check.addArg("NotHeld");
    boot_lock_step.dependOn(&boot_no_k_check.step);
    const discard_lock_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{"MMIO overlay discard"}, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    discard_lock_tests.stack_size = 64 * 1024 * 1024;
    b.step("test-discard-locks", "Exercise discard with real K AS shared and retirement locks").dependOn(&b.addRunArtifact(discard_lock_tests).step);

    const stage5_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{ "stage5", "stage4b" }, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    stage5_tests.stack_size = 64 * 1024 * 1024;
    b.step("test-stage5", "Test mixed-cache arena holes and populate retries under real locks").dependOn(&b.addRunArtifact(stage5_tests).step);

    const shared_discard_step = b.step("test-shared-discard", "Test shared VMO withdrawal and aliases");
    const shared_abi_check = addHostTestCommand(b, &.{"bash"});
    shared_abi_check.addFileArg(b.path("../tests/run-vmo-discard-abi-unit.sh"));
    shared_discard_step.dependOn(&shared_abi_check.step);
    inline for (.{ "shared PTE rejection slot", "shared PTE rejection descriptor" }) |filter| {
        const negative = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{filter}, .use_llvm = true });
        negative.stack_size = 64 * 1024 * 1024;
        const check = addHostTestCommand(b, &.{"python3"});
        check.addFileArg(b.path("../tests/check_shared_pte_panic.py"));
        check.addArtifactArg(negative);
        shared_discard_step.dependOn(&check.step);
    }
    inline for (.{ "shared alias rejection without K", "shared descriptor rejection without AS loan" }) |filter| {
        const negative = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{filter}, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
        negative.stack_size = 64 * 1024 * 1024;
        const check = addHostTestCommand(b, &.{"python3"});
        check.addFileArg(b.path("../tests/check_shared_pte_panic.py"));
        check.addArtifactArg(negative);
        check.addArg("NotHeld");
        shared_discard_step.dependOn(&check.step);
    }
    const shared_discard_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{"shared discard"}, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    shared_discard_tests.stack_size = 64 * 1024 * 1024;
    shared_discard_step.dependOn(&b.addRunArtifact(shared_discard_tests).step);

    const run_mmio_overlay = b.addRunArtifact(mmio_overlay_tests);
    test_step.dependOn(&run_mmio_overlay.step);
    b.step("test-ram-cache-plan", "Test native VM and RAM-cache page-table transactions").dependOn(&run_mmio_overlay.step);
    const identity_tests = b.addTest(.{ .root_module = mmio_overlay_mod, .filters = &.{"thread identity"}, .use_llvm = true });
    identity_tests.stack_size = 64 * 1024 * 1024;
    b.step("test-thread-page", "Test current-thread publication, lifetime and admission").dependOn(&b.addRunArtifact(identity_tests).step);

    const ram_cache_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/memory/ram_cache_policy.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    test_step.dependOn(&b.addRunArtifact(ram_cache_tests).step);
    const direct_map_mod = b.createModule(.{
        .root_source_file = b.path("src/direct_map_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    });
    direct_map_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, direct_map_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf.o");
    // Scratch retirement exercises the real PMM owner, whose linked privileged
    // stubs require LLVM even though host fixtures never execute those stubs.
    const direct_map_tests = b.addTest(.{ .root_module = direct_map_mod, .use_llvm = true, .filters = &.{ "direct map", "scratch prepares", "scratch direct", "image sections", "staged page HHDM", "identity split" } });
    const direct_map_run = b.addRunArtifact(direct_map_tests);
    test_step.dependOn(&direct_map_run.step);
    b.step("test-direct-map", "Test detached boot direct maps and large-page splitting").dependOn(&direct_map_run.step);
    const ram_cache_paging_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/memory/ram_cache_paging.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }) });
    test_step.dependOn(&b.addRunArtifact(ram_cache_paging_tests).step);
    const interrupt_waiter_mod = b.createModule(.{
        .root_source_file = b.path("src/syscalls.zig"),
        .target = target,
        .optimize = optimize,
    });
    interrupt_waiter_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    interrupt_waiter_mod.addCSourceFile(.{ .file = b.path("../tests/interrupt_waiter_host.c"), .flags = &.{ "-std=c11", "-Wall", "-Wextra", "-Werror" } });
    addVerifiedSchedulerHostObject(b, interrupt_waiter_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_interrupt_test.o");
    const interrupt_waiter_tests = b.addTest(.{ .root_module = interrupt_waiter_mod, .filters = &.{ "shootdown interrupt guard", "lifecycle admission", "process timer index", "PIT deadline", "copy window", "pager preflight", "poll item snapshot", "fd info copyout", "MMIO cache admission", "WC identity lease", "WC physical window leases" }, .use_llvm = true });
    interrupt_waiter_tests.stack_size = 512 * 1024 * 1024;
    const interrupt_waiter_run = b.addRunArtifact(interrupt_waiter_tests);
    test_step.dependOn(&interrupt_waiter_run.step);
    b.step("test-process-lifetime", "Run process timer and lifecycle IRQ host regressions").dependOn(&interrupt_waiter_run.step);
    const realtime_clock_mod = b.createModule(.{
        .root_source_file = b.path("src/realtime_clock.zig"),
        .target = target,
        .optimize = optimize,
    });
    // The clock page layout is checked against the runtime ABI at comptime.
    realtime_clock_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const realtime_clock_tests = b.addTest(.{ .root_module = realtime_clock_mod });
    test_step.dependOn(&b.addRunArtifact(realtime_clock_tests).step);
    const tsc_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/tsc_clock.zig"),
        .target = target,
        .optimize = optimize,
    }) });
    tsc_tests.root_module.addImport("kernel_abi_root", kernel_abi_root_mod);
    const tsc_run = b.addRunArtifact(tsc_tests);
    test_step.dependOn(&tsc_run.step);
    const cpu_performance_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/cpu_performance.zig"), .target = target, .optimize = optimize,
    }) });
    const cpu_performance_run = b.addRunArtifact(cpu_performance_tests);
    test_step.dependOn(&cpu_performance_run.step);
    b.step("test-cpu-performance", "Test Intel HWP admission, requests and irreversible failure paths").dependOn(&cpu_performance_run.step);
    const test_clock = b.step("test-clock", "Test clock qualification, bounds and fallback");
    test_clock.dependOn(&tsc_run.step);
    test_clock.dependOn(&b.addRunArtifact(realtime_clock_tests).step);
    const ring_fixture_mod = b.createModule(.{ .root_source_file = b.path("src/kernel_log_ring_test.zig"), .target = target, .optimize = optimize });
    ring_fixture_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const ring_fixture_run = b.addRunArtifact(b.addTest(.{ .root_module = ring_fixture_mod }));
    test_step.dependOn(&ring_fixture_run.step);
    test_clock.dependOn(&ring_fixture_run.step);
    for ([_][]const u8{ "src/hpet.zig", "src/lapic.zig", "src/clockevent.zig", "src/acpi_tables.zig", "src/acpi_ivrs.zig", "src/acpi_dmar.zig", "src/elf_loader.zig", "src/pci.zig" }) |source| {
        const clock_test_mod = b.createModule(.{
            .root_source_file = b.path(if (std.mem.eql(u8, source, "src/pci.zig")) "src/pci_test_root.zig" else source),
            .target = target,
            .optimize = optimize,
        });
        clock_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
        if (std.mem.eql(u8, source, "src/pci.zig"))
            addVerifiedSchedulerHostObject(b, clock_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_pci_test.o");
        // Several roots transitively include naked x86 entry stubs and PKRU /
        // XRSTOR instructions unsupported by Zig's self-hosted x86 encoder.
        const run = b.addRunArtifact(b.addTest(.{
            .root_module = clock_test_mod,
            .use_llvm = true,
            .filters = if (std.mem.eql(u8, source, "src/pci.zig")) &.{
                "PCI", "MCFG", "ECAM", "config address", "authorized BAR",
                "partial 64-bit BAR", "routed interrupt", "IRQ release",
            } else &.{},
        }));
        test_step.dependOn(&run.step);
        if (std.mem.eql(u8, source, "src/hpet.zig") or std.mem.eql(u8, source, "src/lapic.zig") or std.mem.eql(u8, source, "src/clockevent.zig")) test_clock.dependOn(&run.step);
    }
    const vtd_test_mod = b.createModule(.{
        .root_source_file = b.path("src/vtd.zig"),
        .target = target,
        .optimize = optimize,
    });
    const platform_device_test_mod = b.createModule(.{
        .root_source_file = b.path("src/platform_device_test.zig"),
        .target = target,
        .optimize = optimize,
    });
    platform_device_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, platform_device_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_platform_test.o");
    const platform_device_tests = b.addTest(.{ .root_module = platform_device_test_mod, .filters = &.{"platform "} });
    const platform_device_run = b.addRunArtifact(platform_device_tests);
    test_step.dependOn(&platform_device_run.step);
    b.step("test-platform-device", "Test native platform inventory, PIO and IRQ ownership boundaries").dependOn(&platform_device_run.step);
    vtd_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, vtd_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_vtd_test.o");
    const vtd_tests = b.addTest(.{ .root_module = vtd_test_mod, .filters = &.{"VT-d"} });
    vtd_tests.stack_size = 512 * 1024 * 1024;
    const run_vtd_tests = b.addRunArtifact(vtd_tests);
    test_step.dependOn(&run_vtd_tests.step);
    b.step("test-vtd", "Test VT-d isolation, reserved firmware DMA and withdrawal").dependOn(&run_vtd_tests.step);
    const amd_iommu_test_mod = b.createModule(.{
        .root_source_file = b.path("src/amd_iommu.zig"),
        .target = target,
        .optimize = optimize,
    });
    amd_iommu_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, amd_iommu_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_amd_iommu_test.o");
    const amd_iommu_tests = b.addTest(.{ .root_module = amd_iommu_test_mod, .filters = &.{"AMD IOMMU"} });
    amd_iommu_tests.stack_size = 512 * 1024 * 1024;
    test_step.dependOn(&b.addRunArtifact(amd_iommu_tests).step);
    const iommu_test_mod = b.createModule(.{
        .root_source_file = b.path("src/iommu.zig"),
        .target = target,
        .optimize = optimize,
    });
    iommu_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const iommu_tests = b.addTest(.{ .root_module = iommu_test_mod, .filters = &.{"IOMMU boundary"} });
    iommu_tests.stack_size = 512 * 1024 * 1024;
    test_step.dependOn(&b.addRunArtifact(iommu_tests).step);
    const physical_layout_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/physical_layout_test.zig"),
        .target = target,
        .optimize = optimize,
    }) });
    test_step.dependOn(&b.addRunArtifact(physical_layout_tests).step);
    const owned_storage_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/owned_storage_test.zig"),
        .target = target,
        .optimize = optimize,
    }) });
    test_step.dependOn(&b.addRunArtifact(owned_storage_tests).step);
    const cpu_stack_tests = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/arch/x86_64/cpu_stack_layout.zig"),
        .target = target,
        .optimize = optimize,
    }) });
    test_step.dependOn(&b.addRunArtifact(cpu_stack_tests).step);

    const fd_ipc_minimal_mod = b.createModule(.{
        .root_source_file = b.path("../tests/fd_ipc_minimal.zig"),
        .target = target,
        .optimize = optimize,
    });
    fd_ipc_minimal_mod.addImport("kernel", kernel_mod);
    fd_ipc_minimal_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const fd_ipc_minimal_tests = b.addTest(.{
        .root_module = fd_ipc_minimal_mod,
    });
    fd_ipc_minimal_tests.stack_size = 512 * 1024 * 1024;

    const run_fd_ipc_minimal_tests = b.addRunArtifact(fd_ipc_minimal_tests);
    test_step.dependOn(&run_fd_ipc_minimal_tests.step);

    const scheduler_runqueue_test_mod = b.createModule(.{
        .root_source_file = b.path("src/scheduler_runqueue.zig"),
        .target = target,
        .optimize = optimize,
    });
    addVerifiedSchedulerHostObject(b, scheduler_runqueue_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_runqueue_test.o");
    const scheduler_runqueue_tests = b.addTest(.{
        .root_module = scheduler_runqueue_test_mod,
    });
    const run_scheduler_runqueue_tests = b.addRunArtifact(scheduler_runqueue_tests);
    test_step.dependOn(&run_scheduler_runqueue_tests.step);

    const scheduler_context_test_mod = b.createModule(.{
        .root_source_file = b.path("src/scheduler_test.zig"),
        .target = target,
        .optimize = optimize,
    });
    scheduler_context_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, scheduler_context_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_context_test.o");
    const scheduler_context_tests = b.addTest(.{
        .root_module = scheduler_context_test_mod,
        // Handoff negative tests reach the PKRU save/restore instructions;
        // Zig's self-hosted x86 backend cannot encode rdpkru/wrpkru yet.
        .use_llvm = true,
        .filters = if (scheduler_test_filter) |filter| &.{filter} else &.{ "wake preemption", "migration waits", "preferred wake", "controlled thread context", "yield handoff", "futex", "context transfer", "IPC direct", "clock read admission", "AP block", "IPC notify", "thread storage", "uninterruptible wait", "deadline" },
    });
    test_step.dependOn(&b.addRunArtifact(scheduler_context_tests).step);
    const signal_delivery_tests = b.addTest(.{
        .root_module = scheduler_context_test_mod,
        .use_llvm = true,
        .filters = &.{"native signal"},
    });
    const signal_delivery_run = b.addRunArtifact(signal_delivery_tests);
    test_step.dependOn(&signal_delivery_run.step);
    b.step("test-signal-delivery", "Test native signal stack ownership and pending delivery").dependOn(&signal_delivery_run.step);

    const ipc_cost_mod = b.createModule(.{
        .root_source_file = b.path("src/scheduler_connection.zig"),
        .target = b.graph.host,
        .optimize = .ReleaseSafe,
    });
    ipc_cost_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, ipc_cost_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_cost_test.o");
    const ipc_cost_tests = b.addTest(.{ .root_module = ipc_cost_mod, .use_llvm = true, .filters = &.{"IPC host costs"} });
    b.step("test-ipc-costs", "Measure real warm queued IPC stages on the host").dependOn(&b.addRunArtifact(ipc_cost_tests).step);
    const fd_capability_mod = b.createModule(.{ .root_source_file = b.path("src/fd_capability_test.zig"), .target = b.graph.host, .optimize = .Debug });
    fd_capability_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, fd_capability_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_fd_capability_test.o");
    const fd_capability_tests = b.addTest(.{ .root_module = fd_capability_mod, .use_llvm = true, .filters = &.{"FD capability"} });
    const fd_capability_run = b.addRunArtifact(fd_capability_tests);
    test_step.dependOn(&fd_capability_run.step);
    b.step("test-fd-capability", "Test real FD capability writers and reader retirement races").dependOn(&fd_capability_run.step);
    const uninterruptible_wait_mod = b.createModule(.{
        .root_source_file = b.path("src/uninterruptible_wait_test.zig"),
        .target = target,
        .optimize = optimize,
    });
    uninterruptible_wait_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, uninterruptible_wait_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_uninterruptible_wait_test.o");
    const uninterruptible_wait_tests = b.addTest(.{ .root_module = uninterruptible_wait_mod, .use_llvm = true, .filters = &.{"uninterruptible wait"} });
    test_step.dependOn(&b.addRunArtifact(uninterruptible_wait_tests).step);
    const ranked_scheduler_mod = b.createModule(.{
        .root_source_file = b.path("src/lock_diagnostics_scheduler_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    });
    ranked_scheduler_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, ranked_scheduler_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_ranked_context_test.o");
    const standard_test_runner = b.createModule(.{
        .root_source_file = .{ .cwd_relative = b.pathJoin(&.{ b.graph.zig_lib_directory.path.?, "compiler/test_runner.zig" }) },
        .target = b.graph.host,
        .optimize = .Debug,
    });
    const ipc_capacity_mod = b.createModule(.{ .root_source_file = b.path("src/ipc_capacity_test.zig"), .target = b.graph.host, .optimize = .Debug });
    ipc_capacity_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    ipc_capacity_mod.addImport("standard_test_runner", standard_test_runner);
    addVerifiedSchedulerHostObject(b, ipc_capacity_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_capacity_test.o");
    const ipc_capacity_run = b.addRunArtifact(b.addTest(.{ .root_module = ipc_capacity_mod, .use_llvm = true, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server }, .filters = &.{"channel FD4200"} }));
    test_step.dependOn(&ipc_capacity_run.step);
    b.step("test-ipc-capacity", "Test checked channel capacity under finite backing").dependOn(&ipc_capacity_run.step);
    ranked_scheduler_mod.addImport("standard_test_runner", standard_test_runner);
    const ranked_scheduler_tests = b.addTest(.{
        .root_module = ranked_scheduler_mod,
        .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server },
        .use_llvm = true,
        .filters = if (scheduler_test_filter) |filter| &.{filter} else &.{ "wake preemption", "migration waits", "preferred wake", "controlled thread context", "yield handoff", "futex", "context transfer", "IPC direct", "clock read admission", "AP block", "IPC notify", "thread storage", "uninterruptible wait", "deadline" },
    });
    const ranked_scheduler_run = b.addRunArtifact(ranked_scheduler_tests);
    test_step.dependOn(&ranked_scheduler_run.step);
    const lock_test_step = b.step("test-lock-order", "Run lock-order negatives and actual ranked scheduler paths");
    // The focused scheduler target reuses both ordinary and ranked tests;
    // unrelated kernel-fixture/checker failures cannot hide their results.
    const scheduler_step = b.step("test-scheduler", "Run ordinary and checked scheduler publication/transfer regressions");
    scheduler_step.dependOn(&run_scheduler_runqueue_tests.step);
    scheduler_step.dependOn(&b.addRunArtifact(uninterruptible_wait_tests).step);
    scheduler_step.dependOn(&b.addRunArtifact(scheduler_context_tests).step);
    scheduler_step.dependOn(&ranked_scheduler_run.step);
    lock_test_step.dependOn(&ranked_scheduler_run.step);
    lock_test_step.dependOn(&b.addRunArtifact(lock_order_tests).step);
    lock_test_step.dependOn(&bsp_cpu_identity_run.step);
    // Keep entry-path deadline fixtures in a focused root. Importing additional
    // runtime handlers also discovers unrelated host concurrency tests whose
    // CPU identities are not configured for the ranked scheduler runner.
    const wait_deadline_mod = b.createModule(.{
        .root_source_file = b.path("src/wait_deadline_test.zig"),
        .target = b.graph.host, .optimize = .Debug,
    });
    wait_deadline_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    wait_deadline_mod.addImport("standard_test_runner", standard_test_runner);
    addVerifiedSchedulerHostObject(b, wait_deadline_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_wait_deadline_test.o");
    const wait_deadline_tests = b.addTest(.{
        .root_module = wait_deadline_mod, .use_llvm = true,
        .filters = &.{ "deadline K2a", "PI scheduler" },
        .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server },
    });
    wait_deadline_tests.stack_size = 512 * 1024 * 1024;
    const wait_deadline_run = b.addRunArtifact(wait_deadline_tests);
    test_step.dependOn(&wait_deadline_run.step);
    scheduler_step.dependOn(&wait_deadline_run.step);
    lock_test_step.dependOn(&wait_deadline_run.step);

    const ranked_kernel_mod = b.createModule(.{
        .root_source_file = b.path("src/lock_diagnostics_kernel_test.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    });
    ranked_kernel_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, ranked_kernel_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_ranked_kernel_test.o");
    ranked_kernel_mod.addImport("standard_test_runner", standard_test_runner);
    const ranked_kernel_tests = b.addTest(.{
        .root_module = ranked_kernel_mod,
        .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server },
        .use_llvm = true,
        .filters = &.{ "lock admission", "lock ordering", "MMIO overlay", "shootdown interrupt guard", "lifecycle admission", "process timer index", "PIT deadline", "futex plain", "VT-d withdrawal contract", "AMD IOMMU withdrawal contract", "FD capability", "thread storage IPC", "IPC endpoint", "IPC direct" },
    });
    const ipc_endpoint_tests = b.addTest(.{
        .root_module = ranked_kernel_mod,
        .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server },
        .use_llvm = true,
        .filters = &.{ "lock ordering actual caller roots", "IPC endpoint", "thread storage IPC stable block" },
    });
    ipc_endpoint_tests.stack_size = 512 * 1024 * 1024;
    b.step("test-ipc-endpoint", "Run checked IPC endpoint races").dependOn(&b.addRunArtifact(ipc_endpoint_tests).step);
    ranked_kernel_tests.stack_size = 512 * 1024 * 1024;
    const ranked_kernel_run = b.addRunArtifact(ranked_kernel_tests);
    test_step.dependOn(&ranked_kernel_run.step);
    lock_test_step.dependOn(&ranked_kernel_run.step);
    const lock_kernel_step = b.step("test-lock-kernel", "Run lock ordering actual kernel lock callers");
    lock_kernel_step.dependOn(&ranked_kernel_run.step);
    lock_kernel_step.dependOn(&wait_deadline_run.step);
    const lock_boundary_check = addHostTestCommand(b, &.{"python3"});
    lock_boundary_check.addFileArg(b.path("../tests/check_kernel_lock_boundaries.py"));
    test_step.dependOn(&lock_boundary_check.step);
    lock_test_step.dependOn(&lock_boundary_check.step);
    const cpu_codegen_tests = addHostTestCommand(b, &.{ "python3", "-m", "unittest", "discover", "-s" });
    cpu_codegen_tests.addDirectoryArg(b.path("../tests"));
    cpu_codegen_tests.addArgs(&.{ "-p", "test_kernel_cpu_identity_codegen.py" });
    test_step.dependOn(&cpu_codegen_tests.step);
    const frame_codegen_tests = addHostTestCommand(b, &.{ "python3", "-m", "unittest", "discover", "-s" });
    frame_codegen_tests.addDirectoryArg(b.path("../tests"));
    frame_codegen_tests.addArgs(&.{ "-p", "test_kernel_stack_frames.py" });
    test_step.dependOn(&frame_codegen_tests.step);

    const futex_runtime_test_mod = b.createModule(.{
        .root_source_file = b.path("src/futex_test.zig"),
        .target = target,
        .optimize = optimize,
    });
    futex_runtime_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    addVerifiedSchedulerHostObject(b, futex_runtime_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_futex_test.o");
    // Collector retirement and scheduler publication share a transaction;
    // testing only scheduler roots misses the runtime's lock/callback edge.
    const futex_runtime_tests = b.addTest(.{
        .root_module = futex_runtime_test_mod,
        .use_llvm = true,
        .filters = &.{"futex"},
    });
    const futex_runtime_run = b.addRunArtifact(futex_runtime_tests);
    test_step.dependOn(&futex_runtime_run.step);
    const pager_futex_step = b.step("test-pager-futex", "Test fault-free futex comparison under lock");
    pager_futex_step.dependOn(&futex_runtime_run.step);
    const private_admission_check = addHostTestCommand(b, &.{ "python3" });
    private_admission_check.addFileArg(b.path("../tests/check_futex_private_admission.py"));
    test_step.dependOn(&private_admission_check.step);
    pager_futex_step.dependOn(&private_admission_check.step);
    const identity_lock_mod = b.createModule(.{ .root_source_file = b.path("src/futex_test.zig"), .target = target, .optimize = optimize });
    identity_lock_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    identity_lock_mod.addImport("standard_test_runner", b.createModule(.{ .root_source_file = .{ .cwd_relative = b.pathJoin(&.{ b.graph.zig_lib_directory.path.?, "compiler/test_runner.zig" }) }, .target = target, .optimize = optimize }));
    addVerifiedSchedulerHostObject(b, identity_lock_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_identity_lock_test.o");
    const identity_lock_tests = b.addTest(.{ .root_module = identity_lock_mod, .use_llvm = true, .filters = &.{ "futex runtime coverage", "futex S2", "futex S3" }, .test_runner = .{ .path = b.path("src/lock_diagnostics_test_runner.zig"), .mode = .server } });
    const identity_lock_run = b.addRunArtifact(identity_lock_tests);
    b.step("test-futex-identity-lock", "Test S2 identity with actual ranked F/A/V locks").dependOn(&identity_lock_run.step);
    test_step.dependOn(&identity_lock_run.step);


    const smp_test_mod = b.createModule(.{
        .root_source_file = b.path("src/smp.zig"),
        .target = target,
        .optimize = optimize,
    });
    smp_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    const smp_tests = b.addTest(.{ .root_module = smp_test_mod, .filters = &.{ "broadcast", "MMIO alias", "MMIO WC snapshot", "WC PAT setup", "FS/GS bases", "SYSRET" } });
    test_step.dependOn(&b.addRunArtifact(smp_tests).step);

    const stack_paint_options = b.addOptions();
    const stack_high_water = b.option(bool, "stack-high-water", "Paint unused CPU stacks at boot for host-side high-water diagnostics") orelse false;
    stack_paint_options.addOption(bool, "stack_high_water_enabled", stack_high_water);
    const kernel_debug = b.option(bool, "kernel-debug", "Keep kernel debug information and symbols in the boot ELF") orelse false;
    // Keep lookup metadata without enabling debug user-return checks. This
    // lets release/profile-off code pass the same machine-code gates.
    const kernel_symbols = b.option(bool, "kernel-symbols", "Keep ELF lookup metadata without runtime debug checks") orelse false;
    const kernel_lock_check_options = b.addOptions();
    kernel_lock_check_options.addOption(bool, "user_return_checks_enabled", kernel_debug);
    const reference_checks = b.option(bool, "kernel-reference-checks", "Compare maintained references with old table scans (migration only)") orelse false;
    kernel_lock_check_options.addOption(bool, "reference_checks_enabled", reference_checks);
    const lock_checks = b.option(bool, "kernel-lock-checks", "Diagnose audited lock order and IRQ ownership (not production profiling)") orelse false;
    kernel_lock_check_options.addOption(bool, "lock_checks_enabled", lock_checks);
    const log_ring_options = b.addOptions();
    const log_ring_enabled = b.option(bool, "kernel-log-ring", "Expose a bounded kernel-only log to user space for debugging") orelse false;
    log_ring_options.addOption(bool, "log_ring_enabled", log_ring_enabled);
    const smp_profile_options = b.addOptions();
    const smp_profile_enabled = b.option(bool, "smp-profile", "Enable per-CPU SMP diagnostic counters") orelse false;
    smp_profile_options.addOption(bool, "enabled", smp_profile_enabled);
    smp_profile_options.addOption(bool, "lock_detail", smp_profile_enabled and
        (b.option(bool, "smp-lock-detail", "Collect per-operation lock histograms and nested stage timings") orelse true));
    const ipc_profile_options = b.addOptions();
    const b3_profile = b.option(bool, "b3-profile", "Single CPU bounded syscall path experiment; no production ABI") orelse false;
    ipc_profile_options.addOption(bool, "b3_enabled", b3_profile);
    const ipc_profile = b.option(bool, "ipc-profile", "Enable per-CPU native IPC diagnostic counters") orelse false;
    ipc_profile_options.addOption(bool, "ipc_enabled", ipc_profile);
    const wake_trace_enabled = b.option(bool, "wake-trace", "Enable bounded per-CPU wake timelines for stopped-QEMU diagnosis") orelse false;
    ipc_profile_options.addOption(bool, "wake_trace_enabled", wake_trace_enabled);
    const wake_test_affinity = b.option(u8, "scheduler-test-affinity", "Diagnostic only: initapp 1=all CPU0, 2=main CPU0/workers CPU1") orelse 0;
    if (wake_test_affinity > 2) @panic("invalid scheduler-test-affinity");
    ipc_profile_options.addOption(u8, "wake_test_affinity", wake_test_affinity);
    const normal_checkpoint_options = b.addOptions();
    normal_checkpoint_options.addOption([]const u8, "name", "off");
    const clock_test_options = b.addOptions();
    const fault_after_irqs = b.option(u32, "clock-test-fault-after-irqs", "Diagnostic image only: reject the conversion after BSP timer IRQs (0 disables)") orelse 0;
    clock_test_options.addOption(u32, "fault_after_irqs", fault_after_irqs);
    const stop_pit = b.option(bool, "lapic-test-stop-pit", "Diagnostic image only: inject a stopped PIT counter during LAPIC calibration") orelse false;
    clock_test_options.addOption(bool, "lapic_stop_pit", stop_pit);
    const reject_tsc = b.option(bool, "lapic-test-reject-tsc", "Diagnostic image only: reject qualified LAPIC TSC source") orelse false;
    clock_test_options.addOption(bool, "lapic_reject_tsc", reject_tsc);
    // Syscalls and scheduling live in the boot API as well as the entry
    // module. Build both for throughput in the ordinary production kernel.
    const optimize_override = b.option(std.builtin.OptimizeMode, "limine-optimize", "Override Limine entry and boot API optimization");
    const diagnostic_build = kernel_debug or smp_profile_enabled or wake_trace_enabled or lock_checks or
        stack_high_water or reference_checks or log_ring_enabled or ipc_profile or b3_profile or
        wake_test_affinity != 0 or fault_after_irqs != 0 or stop_pit or reject_tsc;
    const limine_optimize = optimize_override orelse if (diagnostic_build) std.builtin.OptimizeMode.ReleaseSmall else .ReleaseFast;
    const strip_after_link = limine_optimize == .ReleaseFast and !kernel_symbols and !diagnostic_build;
    const limine_mod = b.createModule(.{
        .root_source_file = b.path("../bootloader/limine/kernel_entry.zig"),
        .target = limine_target,
        .optimize = limine_optimize,
        .code_model = .kernel,
        // Ring-0 IRQs push onto the interrupted stack, including its red zone.
        .red_zone = false,
        // Profile snapshots resolve exact ELF symbols. Keep this host artifact;
        // strip its boot copy and verify identical PT_LOAD bytes before boot.
        .strip = !strip_after_link and !kernel_symbols and !kernel_debug and !smp_profile_enabled and !wake_trace_enabled,
    });
    const diag_font_files = b.addWriteFiles();
    const diag_font_source = diag_font_files.add("font.zig", "pub const bytes: []const u8 = @embedFile(\"font.psf\");\n");
    _ = diag_font_files.addCopyFile(b.path("../.artifacts/third_party/libvterm-0.3.3/build/font.psf"), "font.psf");
    const kernel_lock_options_mod = kernel_lock_check_options.createModule();
    var boot_api_options: std.Build.Module.CreateOptions = .{
        .root_source_file = b.path("src/bootloader_api.zig"),
        .target = limine_target,
        .optimize = limine_optimize,
        .code_model = .kernel,
        .red_zone = false,
        .imports = &.{
            .{ .name = "clock_test_options", .module = clock_test_options.createModule() },
            .{ .name = "boot_diag_font", .module = b.createModule(.{ .root_source_file = diag_font_source }) },
            .{ .name = "kernel_abi_root", .module = kernel_abi_root_mod },
            .{ .name = "kernel_lock_check_options", .module = kernel_lock_options_mod },
        },
    };
    const kernel_boot_api_mod = b.createModule(boot_api_options);
    boot_api_options.optimize = optimize_override orelse .ReleaseSmall;
    const diagnostic_boot_api = b.createModule(boot_api_options);
    limine_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    limine_mod.addOptions("smp_profile_options", smp_profile_options);
    limine_mod.addOptions("ipc_profile_options", ipc_profile_options);
    limine_mod.addOptions("kernel_log_ring_options", log_ring_options);
    limine_mod.addImport("kernel_lock_check_options", kernel_lock_options_mod);
    limine_mod.addOptions("stack_paint_options", stack_paint_options);
    limine_mod.addOptions("boot_checkpoint_options", normal_checkpoint_options);
    limine_mod.addImport("kernel_boot_api", kernel_boot_api_mod);
    addVerifiedSchedulerElfObject(b, limine_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_limine.o", lock_checks);
    const limine_kernel = b.addExecutable(.{
        .name = "pacha-kernel",
        .root_module = limine_mod,
    });
    limine_kernel.entry = .{ .symbol_name = "_start" };
    limine_kernel.setLinkerScript(b.path("../bootloader/limine/kernel.ld"));
    // Stripping during Zig compilation also changes code generation. Strip
    // the linked ELF so the boot copy executes the audited instructions.
    var boot_elf = limine_kernel.getEmittedBin();
    if (strip_after_link) {
        // Hosts without binutils can load the same ELF with symbols intact.
        const objcopy = b.findProgram(&.{ "llvm-objcopy", "objcopy" }, &.{}) catch null;
        if (objcopy) |tool| {
            const strip = b.addSystemCommand(&.{ tool, "--strip-all" });
            strip.addFileArg(boot_elf);
            boot_elf = strip.addOutputFileArg("pacha-kernel.elf");
        }
    }
    const install_limine = b.addInstallBinFile(boot_elf, "limine/pacha-kernel.elf");
    const limine_step = b.step("limine", "Build Limine kernel ELF");
    limine_step.dependOn(&install_limine.step);
    const cpu_codegen_check = b.addSystemCommand(&.{"python3"});
    cpu_codegen_check.addFileArg(b.path("../tests/check_kernel_cpu_identity_codegen.py"));
    cpu_codegen_check.addFileArg(limine_kernel.getEmittedBin());
    b.step("check-cpu-identity-codegen", "Audit live-XState CPU lookup (requires -Dkernel-debug=true)").dependOn(&cpu_codegen_check.step);
    // Stripped ELFs have no internal lookup symbols. Every symbol-bearing
    // production build checks its actual machine code before installation;
    // use both lock-check options when validating this boundary.
    if (kernel_debug) install_limine.step.dependOn(&cpu_codegen_check.step);
    const scalar_codegen_check = b.addSystemCommand(&.{"python3"});
    scalar_codegen_check.addFileArg(b.path("../tests/check_kernel_scalar_codegen.py"));
    scalar_codegen_check.addFileInput(b.path("../tests/check_kernel_cpu_identity_codegen.py"));
    scalar_codegen_check.addFileArg(limine_kernel.getEmittedBin());
    if (kernel_debug) install_limine.step.dependOn(&scalar_codegen_check.step);
    const xstate_transition_test = b.addTest(.{ .root_module = b.createModule(.{
        .root_source_file = b.path("src/ipc_xstate_transition.zig"),
        .target = target,
        .optimize = optimize,
    }) });
    test_step.dependOn(&b.addRunArtifact(xstate_transition_test).step);
    const scalar_tests = addHostTestCommand(b, &.{ "python3", "-m", "unittest", "discover", "-s", "../tests", "-p", "test_kernel_scalar_codegen.py" });
    test_step.dependOn(&scalar_tests.step);
    const frame_codegen_check = b.addSystemCommand(&.{"python3"});
    frame_codegen_check.addFileArg(b.path("../tests/check_kernel_stack_frames.py"));
    frame_codegen_check.addFileInput(b.path("../tests/check_kernel_cpu_identity_codegen.py"));
    frame_codegen_check.addFileInput(b.path("../tests/kernel_stack_switch_contracts.json"));
    frame_codegen_check.addFileArg(limine_kernel.getEmittedBin());
    b.step("check-stack-frames", "Audit per-function stack bounds (requires -Dkernel-debug=true)").dependOn(&frame_codegen_check.step);
    // The real symbols ELF is the contract: inlining and late stack changes
    // are invisible to source array-size checks. Stripped builds lack names.
    if (kernel_debug) install_limine.step.dependOn(&frame_codegen_check.step);

    // A separate, opt-in copy of the production boot path records the first
    // post-CR3 checkpoint and the terminal kernel log on GOP. It never
    // replaces the ordinary live kernel or changes its userland ABI.
    const diag_options = b.addOptions();
    diag_options.addOption([]const u8, "name", "DIAG");
    const diag_mod = b.createModule(.{
        .root_source_file = b.path("../bootloader/limine/kernel_entry.zig"),
        .target = limine_target,
        .optimize = .ReleaseSmall,
        .code_model = .kernel,
        .red_zone = false,
        .strip = !kernel_debug,
    });
    diag_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    diag_mod.addOptions("smp_profile_options", smp_profile_options);
    diag_mod.addOptions("ipc_profile_options", ipc_profile_options);
    diag_mod.addOptions("kernel_log_ring_options", log_ring_options);
    diag_mod.addImport("kernel_lock_check_options", kernel_lock_options_mod);
    diag_mod.addOptions("stack_paint_options", stack_paint_options);
    diag_mod.addOptions("boot_checkpoint_options", diag_options);
    diag_mod.addImport("kernel_boot_api", diagnostic_boot_api);
    addVerifiedSchedulerElfObject(b, diag_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_diag.o", lock_checks);
    const diag_exe = b.addExecutable(.{ .name = "pacha-boot-diag", .root_module = diag_mod });
    diag_exe.entry = .{ .symbol_name = "_start" };
    diag_exe.setLinkerScript(b.path("../bootloader/limine/kernel.ld"));
    const diag_step = b.step("boot-diag", "Build isolated post-CR3 GOP diagnostic ELF");
    diag_step.dependOn(&b.addInstallArtifact(diag_exe, .{
        .dest_sub_path = "limine/DIAGBOOT.ELF",
    }).step);

    // QEMU-only display regression: halt after E so the GOP text and the
    // centralized halt-log renderer remain visible for screenshot inspection.
    const diag_test_options = b.addOptions();
    diag_test_options.addOption([]const u8, "name", if (b.option(bool, "boot-diag-vtd", "Read firmware VT-d state and halt before IOMMU initialization") orelse false) "DIAGVTD" else "DIAGTEST");
    const diag_test_mod = b.createModule(.{
        .root_source_file = b.path("../bootloader/limine/kernel_entry.zig"),
        .target = limine_target,
        .optimize = .ReleaseSmall,
        .code_model = .kernel,
        .red_zone = false,
        .strip = true,
    });
    diag_test_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
    diag_test_mod.addOptions("smp_profile_options", smp_profile_options);
    diag_test_mod.addOptions("ipc_profile_options", ipc_profile_options);
    diag_test_mod.addOptions("kernel_log_ring_options", log_ring_options);
    diag_test_mod.addImport("kernel_lock_check_options", kernel_lock_options_mod);
    diag_test_mod.addOptions("stack_paint_options", stack_paint_options);
    diag_test_mod.addOptions("boot_checkpoint_options", diag_test_options);
    diag_test_mod.addImport("kernel_boot_api", diagnostic_boot_api);
    addVerifiedSchedulerElfObject(b, diag_test_mod, "../verified/scheduling/src/pacha_eevdf.c", "pacha_eevdf_diag_test.o", lock_checks);
    const diag_test_exe = b.addExecutable(.{ .name = "pacha-boot-diag-test", .root_module = diag_test_mod });
    diag_test_exe.entry = .{ .symbol_name = "_start" };
    diag_test_exe.setLinkerScript(b.path("../bootloader/limine/kernel.ld"));
    const diag_test_step = b.step("boot-diag-test", "Build QEMU-only GOP diagnostic halt regression ELF");
    diag_test_step.dependOn(&b.addInstallArtifact(diag_test_exe, .{
        .dest_sub_path = "limine/DIAGTEST.ELF",
    }).step);

    // These images execute the real kernel boot path up to one selected
    // checkpoint, then use the reset signal proven on the B550. The ordinary
    // kernel above always compiles the checkpoint branch out.
    const checkpoint_step = b.step("entry-checkpoints", "Build production-path Limine reset checkpoints");
    for ([_][]const u8{ "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "N" }) |checkpoint| {
        const checkpoint_options = b.addOptions();
        checkpoint_options.addOption([]const u8, "name", checkpoint);
        const checkpoint_mod = b.createModule(.{
            .root_source_file = b.path("../bootloader/limine/kernel_entry.zig"),
            .target = limine_target,
            .optimize = .ReleaseSmall,
            .code_model = .kernel,
            .red_zone = false,
            .strip = true,
        });
        checkpoint_mod.addImport("kernel_abi_root", kernel_abi_root_mod);
        checkpoint_mod.addOptions("smp_profile_options", smp_profile_options);
        checkpoint_mod.addOptions("ipc_profile_options", ipc_profile_options);
        checkpoint_mod.addOptions("kernel_log_ring_options", log_ring_options);
        checkpoint_mod.addImport("kernel_lock_check_options", kernel_lock_options_mod);
        checkpoint_mod.addOptions("stack_paint_options", stack_paint_options);
        checkpoint_mod.addOptions("boot_checkpoint_options", checkpoint_options);
        checkpoint_mod.addImport("kernel_boot_api", diagnostic_boot_api);
        addVerifiedSchedulerElfObject(b, checkpoint_mod, "../verified/scheduling/src/pacha_eevdf.c", b.fmt("pacha_eevdf_checkpoint_{s}.o", .{checkpoint}), lock_checks);
        const checkpoint_exe = b.addExecutable(.{
            .name = b.fmt("pacha-checkpoint-{s}", .{checkpoint}),
            .root_module = checkpoint_mod,
        });
        checkpoint_exe.entry = .{ .symbol_name = "_start" };
        checkpoint_exe.setLinkerScript(b.path("../bootloader/limine/kernel.ld"));
        checkpoint_step.dependOn(&b.addInstallArtifact(checkpoint_exe, .{
            .dest_sub_path = b.fmt("limine/CHECK{s}.ELF", .{checkpoint}),
        }).step);
    }

    // Real-machine entry probes are separate Limine executables. They never
    // enter the production kernel or alter its boot path and are not built by
    // the default/kernel steps.
    const entry_probe_step = b.step("entry-probes", "Build standalone real-machine Limine entry probes");
    for ([_]struct { name: []const u8, source: []const u8, output: []const u8 }{
        .{ .name = "pacha-entry-gop", .source = "../bootloader/limine/entry_probe_gop.zig", .output = "limine/ENTRYGOP.ELF" },
        .{ .name = "pacha-entry-reset", .source = "../bootloader/limine/entry_probe_reset.zig", .output = "limine/ENTRYRST.ELF" },
    }) |probe| {
        const probe_mod = b.createModule(.{
            .root_source_file = b.path(probe.source),
            .target = limine_target,
            .optimize = .ReleaseSmall,
            .code_model = .kernel,
            .red_zone = false,
            .strip = true,
        });
        const probe_exe = b.addExecutable(.{ .name = probe.name, .root_module = probe_mod });
        probe_exe.entry = .{ .symbol_name = "_start" };
        probe_exe.setLinkerScript(b.path("../bootloader/limine/kernel.ld"));
        entry_probe_step.dependOn(&b.addInstallArtifact(probe_exe, .{
            .dest_sub_path = probe.output,
        }).step);
    }

    // Generate a tiny module alongside its PSF file so @embedFile is a
    // declared build input, not an implicit dependency on a hard-coded path.
    const ivrs_font_files = b.addWriteFiles();
    const ivrs_font_source = ivrs_font_files.add("font.zig", "pub const bytes: []const u8 = @embedFile(\"font.psf\");\n");
    _ = ivrs_font_files.addCopyFile(b.path("../.artifacts/third_party/libvterm-0.3.3/build/font.psf"), "font.psf");
    const ivrs_font_mod = b.createModule(.{ .root_source_file = ivrs_font_source });
    const ivrs_probe_mod = b.createModule(.{
        .root_source_file = b.path("../bootloader/limine/entry_probe_ivrs.zig"),
        .target = limine_target,
        .optimize = .ReleaseSmall,
        .code_model = .kernel,
        .red_zone = false,
        .strip = true,
    });
    ivrs_probe_mod.addImport("ivrs_probe_font", ivrs_font_mod);
    ivrs_probe_mod.addImport("acpi_ivrs", b.createModule(.{
        .root_source_file = b.path("src/acpi_ivrs.zig"),
        .target = limine_target,
        .optimize = .ReleaseSmall,
    }));
    const ivrs_probe_exe = b.addExecutable(.{ .name = "pacha-entry-ivrs", .root_module = ivrs_probe_mod });
    ivrs_probe_exe.entry = .{ .symbol_name = "_start" };
    ivrs_probe_exe.setLinkerScript(b.path("../bootloader/limine/kernel.ld"));
    entry_probe_step.dependOn(&b.addInstallArtifact(ivrs_probe_exe, .{
        .dest_sub_path = "limine/ENTRYIVRS.ELF",
    }).step);
    const ivrs_probe_test_mod = b.createModule(.{
        .root_source_file = b.path("../bootloader/limine/entry_probe_ivrs.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    });
    ivrs_probe_test_mod.addImport("ivrs_probe_font", ivrs_font_mod);
    ivrs_probe_test_mod.addImport("acpi_ivrs", b.createModule(.{
        .root_source_file = b.path("src/acpi_ivrs.zig"),
        .target = b.graph.host,
        .optimize = .Debug,
    }));
    b.step("entry-probes-test", "Test standalone IVRS probe's bounds and PCI policy")
        .dependOn(&b.addRunArtifact(b.addTest(.{ .root_module = ivrs_probe_test_mod })).step);

    const default_step = b.step("kernel", "Build bootable kernel ELF");
    default_step.dependOn(&install_limine.step);
    b.default_step.dependOn(&install_limine.step);
}
