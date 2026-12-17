/**
 * Finds the tools that build AppSandbox, and says which are missing.
 *
 *   node  Node.js 22 or later, which runs the Script\ packages.
 *   msvc  Visual Studio (or its Build Tools) with MSBuild and the MSVC C++ build tools
 *         for this platform, including the v143 toolset that the projects use.
 *   sdk   A Windows 10/11 SDK with the user-mode headers and libraries.
 *   wdk   The Windows Driver Kit, for npm run build-all only: the kernel-mode headers and
 *         libraries for the newest SDK (the driver projects target it), and the WDK's
 *         Visual Studio integration (the WindowsKernelModeDriver10.0 and
 *         WindowsUserModeDriver10.0 toolsets).
 */
import { existsSync, readdirSync } from "node:fs";
import path from "node:path";
import { output } from "./Process.ts";

export type Platform = "x64" | "ARM64";
export type RequirementId = "node" | "msvc" | "sdk" | "wdk";

export const minimumNodeMajor = 22;

const msbuildComponent = "Microsoft.Component.MSBuild";

/** The Visual Studio component with the MSVC build tools for `platform`. */
export function vcToolsComponent(platform: Platform): string {
    return platform === "x64"
        ? "Microsoft.VisualStudio.Component.VC.Tools.x86.x64"
        : "Microsoft.VisualStudio.Component.VC.Tools.ARM64";
}

const driverToolsets = ["WindowsKernelModeDriver10.0", "WindowsUserModeDriver10.0"] as const;

export type VsInstance = {
    readonly name: string;
    readonly path: string;
    readonly version: string;
    readonly major: number;
    /** The Build Tools product, which has its own component IDs for some features. */
    readonly buildTools: boolean;
    readonly components: ReadonlySet<string>;
    /** The C++ platform toolsets installed for the platform being checked. */
    readonly toolsets: ReadonlySet<string>;
};

export type Machine = {
    readonly platform: Platform;
    readonly nodeVersion: string;
    readonly visualStudio: readonly VsInstance[];
    /** Windows SDK versions with user-mode headers and libraries, oldest first. */
    readonly sdkVersions: readonly string[];
    /** Versions with the WDK's kernel-mode headers and libraries, oldest first. */
    readonly wdkVersions: readonly string[];
    readonly winget: boolean;
};

export type Status = {
    readonly id: RequirementId;
    readonly title: string;
    /** "build-all" when only npm run build-all needs it. */
    readonly neededFor: "build" | "build-all";
    readonly ok: boolean;
    readonly detail: string;
    /** False when this script can't install it, and `detail` says what to do. */
    readonly installable: boolean;
};

/** The machine's architecture, even when Node itself runs emulated. */
export function hostPlatform(): Platform {
    const arch = process.env["PROCESSOR_ARCHITEW6432"] ?? process.env["PROCESSOR_ARCHITECTURE"] ?? "";
    switch (arch.toUpperCase()) {
        case "AMD64":
            return "x64";
        case "ARM64":
            return "ARM64";
        default:
            throw new Error(`AppSandbox doesn't build on this machine's architecture (${arch}).`);
    }
}

function programFilesX86(): string {
    return process.env["ProgramFiles(x86)"] ?? "C:\\Program Files (x86)";
}

/** The Visual Studio Installer's folder, which has vswhere.exe and setup.exe. */
export function vsInstallerDirectory(): string {
    return path.win32.join(programFilesX86(), "Microsoft Visual Studio", "Installer");
}

function subdirectories(directory: string): string[] {
    try {
        return readdirSync(directory, { withFileTypes: true }).filter((e) => e.isDirectory()).map((e) => e.name);
    } catch {
        return [];
    }
}

/** Toolsets under every MSBuild\Microsoft\VC\v*\Platforms\<platform>\PlatformToolsets. */
function toolsetsOf(installationPath: string, platform: Platform): Set<string> {
    const vc = path.win32.join(installationPath, "MSBuild", "Microsoft", "VC");
    const toolsets = new Set<string>();
    for (const version of subdirectories(vc)) {
        for (const name of subdirectories(path.win32.join(vc, version, "Platforms", platform, "PlatformToolsets"))) {
            toolsets.add(name);
        }
    }
    return toolsets;
}

type VsWhereInstance = {
    readonly displayName?: string;
    readonly installationPath?: string;
    readonly installationVersion?: string;
    readonly productId?: string;
    readonly isComplete?: boolean;
    readonly packages?: readonly { readonly id?: string }[];
};

function findVisualStudio(platform: Platform): VsInstance[] {
    const vswhere = path.win32.join(vsInstallerDirectory(), "vswhere.exe");
    if (!existsSync(vswhere)) {
        return [];
    }
    const json = output(vswhere, ["-all", "-products", "*", "-prerelease", "-format", "json", "-utf8", "-include", "packages"]);
    if (json === undefined) {
        return [];
    }
    let found: VsWhereInstance[];
    try {
        found = JSON.parse(json) as VsWhereInstance[];
    } catch {
        return [];
    }
    const instances: VsInstance[] = [];
    for (const vs of found) {
        // An incomplete instance is one whose install or update failed part way.
        if (vs.installationPath === undefined || vs.isComplete === false) {
            continue;
        }
        const version = vs.installationVersion ?? "0";
        instances.push({
            name: vs.displayName ?? "Visual Studio",
            path: vs.installationPath,
            version,
            major: Number.parseInt(version, 10) || 0,
            buildTools: vs.productId === "Microsoft.VisualStudio.Product.BuildTools",
            components: new Set((vs.packages ?? []).flatMap((p) => (p.id === undefined ? [] : [p.id]))),
            toolsets: toolsetsOf(vs.installationPath, platform),
        });
    }
    // Newest first.
    return instances.sort((a, b) => compareVersions(b.version, a.version));
}

function compareVersions(a: string, b: string): number {
    const pa = a.split(".").map((n) => Number.parseInt(n, 10) || 0);
    const pb = b.split(".").map((n) => Number.parseInt(n, 10) || 0);
    for (let i = 0; i < Math.max(pa.length, pb.length); i++) {
        const d = (pa[i] ?? 0) - (pb[i] ?? 0);
        if (d !== 0) {
            return d;
        }
    }
    return 0;
}

/** KitsRoot10 from the registry, or the default location. */
function kitsRoot(): string {
    for (const view of ["/reg:64", "/reg:32"]) {
        const text = output("reg.exe", ["query", "HKLM\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", "/v", "KitsRoot10", view]);
        const match = text?.match(/KitsRoot10\s+REG_\w+\s+(.+)/);
        if (match?.[1] !== undefined) {
            return match[1].trim();
        }
    }
    return path.win32.join(programFilesX86(), "Windows Kits", "10");
}

/** Kit versions whose Include and Lib folders have `header` and `library` for `platform`. */
function kitVersions(root: string, platform: Platform, header: string, library: string): string[] {
    const lib = platform === "x64" ? "x64" : "arm64";
    return subdirectories(path.win32.join(root, "Include"))
        .filter((v) => /^10\.0\.\d+\.\d+$/.test(v))
        .filter((v) => existsSync(path.win32.join(root, "Include", v, header)))
        .filter((v) => existsSync(path.win32.join(root, "Lib", v, path.win32.dirname(library), lib, path.win32.basename(library))))
        .sort(compareVersions);
}

export function detect(platform: Platform): Machine {
    const root = kitsRoot();
    return {
        platform,
        nodeVersion: process.versions.node,
        visualStudio: findVisualStudio(platform),
        sdkVersions: kitVersions(root, platform, "um\\Windows.h", "um\\kernel32.lib"),
        wdkVersions: kitVersions(root, platform, "km\\wdm.h", "km\\ntoskrnl.lib"),
        winget: output("winget.exe", ["--version"]) !== undefined,
    };
}

/** A Visual Studio instance that can build the C++ projects for the platform. */
function hasCpp(vs: VsInstance, platform: Platform): boolean {
    return (
        vs.components.has(msbuildComponent) &&
        vs.components.has(vcToolsComponent(platform)) &&
        (vs.toolsets.has("v143") || vs.toolsets.has("v145"))
    );
}

/**
 * The Visual Studio instance to build with, or to add components to: one with the C++
 * tools (one with v143 first), else the newest instance, else undefined.
 */
export function targetInstance(machine: Machine): VsInstance | undefined {
    const cpp = machine.visualStudio.filter((vs) => hasCpp(vs, machine.platform));
    return cpp.find((vs) => vs.toolsets.has("v143")) ?? cpp[0] ?? machine.visualStudio[0];
}

/** The newest SDK, which projects with WindowsTargetPlatformVersion 10.0 build against. */
export function newestSdk(machine: Machine): string | undefined {
    return machine.sdkVersions.at(-1);
}

function describe(vs: VsInstance): string {
    return `${vs.name} ${vs.version}`;
}

function nodeStatus(machine: Machine): Status {
    const major = Number.parseInt(machine.nodeVersion, 10);
    const ok = major >= minimumNodeMajor;
    return {
        id: "node",
        title: "Node.js",
        neededFor: "build",
        ok,
        detail: ok
            ? `${machine.nodeVersion}`
            : `${machine.nodeVersion} is too old. Install Node.js ${String(minimumNodeMajor)} or later (winget install OpenJS.NodeJS.LTS), then run this again.`,
        installable: false,
    };
}

function msvcStatus(machine: Machine): Status {
    const base = { id: "msvc", title: "C++ build tools", neededFor: "build" } as const;
    const vs = targetInstance(machine);
    if (vs === undefined || !hasCpp(vs, machine.platform)) {
        return {
            ...base,
            ok: false,
            detail:
                vs === undefined
                    ? `No Visual Studio found. Visual Studio 2022 Build Tools with the C++ build tools for ${machine.platform} will be installed.`
                    : `${describe(vs)} doesn't have the C++ build tools for ${machine.platform}. They will be added to it.`,
            installable: true,
        };
    }
    if (vs.toolsets.has("v143")) {
        return { ...base, ok: true, detail: `${describe(vs)}, toolset v143`, installable: true };
    }
    // Visual Studio 2026 has only v145 until the VS 2022 (v143) build tools are added.
    const canAdd = machine.platform === "x64" && vs.major >= 18;
    return {
        ...base,
        ok: false,
        detail: canAdd
            ? `${describe(vs)} has only the v145 toolset. The MSVC v143 build tools will be added to it. Or skip this and build with --toolset v145.`
            : `${describe(vs)} has only the v145 toolset. Build with --toolset v145, or add the MSVC v143 build tools for ${machine.platform} in the Visual Studio Installer.`,
        installable: canAdd,
    };
}

function sdkStatus(machine: Machine): Status {
    const newest = newestSdk(machine);
    return {
        id: "sdk",
        title: "Windows SDK",
        neededFor: "build",
        ok: newest !== undefined,
        detail: newest ?? `No Windows SDK with ${machine.platform} libraries found. Windows 11 SDK 10.0.26100 will be installed.`,
        installable: true,
    };
}

function wdkStatus(machine: Machine): Status {
    const base = { id: "wdk", title: "Windows Driver Kit", neededFor: "build-all", installable: true } as const;
    const sdk = newestSdk(machine);
    if (sdk === undefined) {
        return { ...base, ok: false, detail: "Needs the Windows SDK first. The WDK will match it." };
    }
    const kit = machine.wdkVersions.includes(sdk);
    const vs = targetInstance(machine);
    const integration = vs !== undefined && driverToolsets.every((t) => vs.toolsets.has(t));
    const problems = [
        ...(kit ? [] : [`no kernel-mode headers and libraries for SDK ${sdk} (the newest SDK, which the drivers build against)`]),
        ...(integration ? [] : [`no driver toolsets in ${vs === undefined ? "Visual Studio" : describe(vs)}`]),
    ];
    return {
        ...base,
        ok: problems.length === 0,
        detail: problems.length === 0 ? `${sdk}, with Visual Studio integration` : `Missing: ${problems.join("; ")}.`,
    };
}

export function evaluate(machine: Machine): Status[] {
    return [nodeStatus(machine), msvcStatus(machine), sdkStatus(machine), wdkStatus(machine)];
}
