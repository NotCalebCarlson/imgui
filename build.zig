const std = @import("std");

const imgui = "external/imgui/";
const hwinfo = "external/hwinfo/";

const cpp_sources = [_][]const u8{
    "src/main.cpp",
    "src/ui.cpp",
    "src/activity.cpp",
    "src/network.cpp",
    "src/log.cpp",
    "src/counter.cpp",
    "src/hardware.cpp",
    "src/update.cpp",
    "src/auto_resume.cpp",
    "src/activation.cpp",

    imgui ++ "imgui.cpp",
    imgui ++ "imgui_draw.cpp",
    imgui ++ "imgui_demo.cpp",
    imgui ++ "imgui_tables.cpp",
    imgui ++ "imgui_widgets.cpp",
    imgui ++ "backends/imgui_impl_win32.cpp",
    imgui ++ "backends/imgui_impl_dx11.cpp",

    hwinfo ++ "src/windows/battery.cpp",
    hwinfo ++ "src/windows/computer.cpp",
    hwinfo ++ "src/windows/cpu.cpp",
    hwinfo ++ "src/windows/disk.cpp",
    hwinfo ++ "src/windows/gpu.cpp",
    hwinfo ++ "src/windows/mainboard.cpp",
    hwinfo ++ "src/windows/network.cpp",
    hwinfo ++ "src/windows/os.cpp",
    hwinfo ++ "src/windows/ram.cpp",
    hwinfo ++ "src/windows/resource_limits.cpp",
    hwinfo ++ "src/windows/virtualization.cpp",
    hwinfo ++ "src/windows/wmi_wrapper.cpp",
    hwinfo ++ "src/windows/monitoring/cpu.cpp",
    hwinfo ++ "src/windows/monitoring/gpu.cpp",
    hwinfo ++ "src/windows/monitoring/ram.cpp",

    hwinfo ++ "src/common/cpu_sampler.cpp",
    hwinfo ++ "src/common/ram_smbios.cpp",
    hwinfo ++ "src/common/gpu/adlx.cpp",
    hwinfo ++ "src/common/gpu/backends.cpp",
    hwinfo ++ "src/common/gpu/cuda.cpp",
    hwinfo ++ "src/common/gpu/intel.cpp",
    hwinfo ++ "src/common/gpu/level_zero.cpp",
    hwinfo ++ "src/common/gpu/merge.cpp",
    hwinfo ++ "src/common/gpu/nvidia.cpp",
    hwinfo ++ "src/common/gpu/nvml.cpp",
    hwinfo ++ "src/common/gpu/opencl.cpp",
    hwinfo ++ "src/common/gpu/sampler.cpp",
};

const include_dirs = [_][]const u8{
    "src",
    "compat",
    "include",
    imgui,
    imgui ++ "backends",
    hwinfo ++ "include",
    hwinfo ++ "src",
    hwinfo ++ "third_party",
};

const system_libs = [_][]const u8{
    "d3d11",    "dxgi",     "d3dcompiler_47", "gdi32",   "imm32",
    "user32",   "kernel32", "shell32",        "dwmapi",  "wbemuuid",
    "ole32",    "oleaut32", "iphlpapi",       "ws2_32",  "pdh",
    "advapi32", "bthprops", "powrprof",       "propsys", "wlanapi",
    "cfgmgr32", "ntdll",
};

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{
        .default_target = .{ .cpu_arch = .x86_64, .os_tag = .windows, .abi = .gnu },
    });
    const optimize = b.standardOptimizeOption(.{});

    const mod = b.createModule(.{
        .target = target,
        .optimize = optimize,
        .link_libc = true,
        .link_libcpp = true,
    });

    // Clang writes one compilation database entry per compiled file here.
    const cdb_dir = b.pathFromRoot(".zig-cache/cdb");
    mod.addCSourceFiles(.{
        .files = &cpp_sources,
        .flags = &.{ "-std=c++23", "-gen-cdb-fragment-path", cdb_dir },
    });
    mod.addCMacro("HWINFO_STATIC", "1");
    for (include_dirs) |dir| mod.addIncludePath(b.path(dir));
    for (system_libs) |lib| mod.linkSystemLibrary(lib, .{});

    embedPciHeader(b, mod, "pci.ids.h", "pci_ids", false);
    embedPciHeader(b, mod, "pci_vendors.h", "pci_vendors", true);

    const exe = b.addExecutable(.{
        .name = "app",
        .root_module = mod,
        .win32_manifest = b.path("app.manifest"),
    });
    exe.subsystem = .Windows;
    // Copy the executable to build-zig/ in the project root.
    const copy = b.addUpdateSourceFiles();
    copy.addCopyFileToSource(exe.getEmittedBin(), "build-zig/app.exe");
    copy.addCopyFileToSource(exe.getEmittedPdb(), "build-zig/app.pdb");
    b.getInstallStep().dependOn(&copy.step);

    const run = b.addSystemCommand(&.{"wine"});
    run.addArtifactArg(exe);
    run.setEnvironmentVariable("WINEDEBUG", "-all");
    run.step.dependOn(&copy.step);
    b.step("run", "Run the app under Wine").dependOn(&run.step);

    // Merge cached fragments, dropping stale entries and per-feature CPU flags
    // and making project-root paths relative for clangd.
    const merge =
        \\cat .zig-cache/cdb/*.json |
        \\sed -e 's/"-Xclang", "-target-feature", "-Xclang", "[^"]*", //g' -e "s|$(pwd)/|./|g" |
        \\awk 'match($0, /"file": "[^"]+"/) { file = substr($0, RSTART + 9, RLENGTH - 10); if (seen[file]++) next; sub(/,$/, ""); entries[++count] = $0 } END { print "["; for (i = 1; i <= count; i++) printf "%s%s\n", entries[i], (i < count ? "," : ""); print "]" }' > compile_commands.json
    ;
    const cdb = b.addSystemCommand(&.{ "sh", "-c", merge });
    cdb.setCwd(b.path("."));
    cdb.step.dependOn(&copy.step);
    b.step("cdb", "Write compile_commands.json for clangd").dependOn(&cdb.step);
}

/// Generates a header from pci.ids using hwinfo's CMake script.
fn embedPciHeader(
    b: *std.Build,
    mod: *std.Build.Module,
    file_name: []const u8,
    symbol: []const u8,
    vendors_only: bool,
) void {
    const cmake = b.addSystemCommand(&.{"cmake"});
    cmake.addPrefixedFileArg("-DINPUT=", b.path(hwinfo ++ "data/pci.ids"));
    const header = cmake.addPrefixedOutputFileArg("-DOUTPUT=", file_name);
    cmake.addArg(b.fmt("-DNAME={s}", .{symbol}));
    if (vendors_only) cmake.addArg("-DVENDORS_ONLY=ON");
    cmake.addArg("-P");
    cmake.addFileArg(b.path(hwinfo ++ "data/embed.cmake"));

    mod.addIncludePath(header.dirname());
}
