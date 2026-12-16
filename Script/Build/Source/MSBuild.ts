import { existsSync } from "node:fs";
import path from "node:path";
import { info } from "./Log.ts";
import { outputLines, queryPowerShell, runInConsole } from "./Process.ts";

export type Platform = "x64" | "ARM64";
export type Configuration = "Debug" | "Release";

/**
 * What to build.
 *   app: the AppSandbox project and the projects it depends on in AppSandbox.sln
 *        (AppSandboxCore, AppSandboxDrag, the guest agents and the NVIDIA shims).
 *        No drivers, so the WDK isn't needed.
 *   all: every project in AppSandbox.sln, including the VDD, VAD and SHM drivers and
 *        their packages, iso-patch and AppSandboxPackage (whose signing and zipping
 *        step is skipped).
 */
export type Scope = "app" | "all";

/** The machine's architecture, even when Node itself runs emulated. */
export function hostPlatform(): Platform {
    const arch = process.env["PROCESSOR_ARCHITEW6432"] ?? process.env["PROCESSOR_ARCHITECTURE"] ?? "";
    switch (arch.toUpperCase()) {
        case "AMD64":
            return "x64";
        case "ARM64":
            return "ARM64";
        default:
            throw new Error(`AppSandbox doesn't support this machine's architecture (${arch}).`);
    }
}

/** Where a build of AppSandbox.vcxproj puts its output. */
export function binDirectory(repo: string, configuration: Configuration, platform: Platform): string {
    return path.win32.join(repo, "bin", platform === "ARM64" ? `${configuration}-ARM64` : configuration);
}

function vswhere(args: readonly string[]): string[] {
    const programFilesX86 = process.env["ProgramFiles(x86)"] ?? "C:\\Program Files (x86)";
    const exe = path.win32.join(programFilesX86, "Microsoft Visual Studio", "Installer", "vswhere.exe");
    if (!existsSync(exe)) {
        throw new Error("Visual Studio was not found (vswhere.exe is missing).");
    }
    return outputLines(exe, args);
}

function findMSBuild(): string {
    // The projects use the Visual Studio 2022 (v143) toolset, so prefer a VS 2022 install.
    const roots = [
        ...vswhere(["-products", "*", "-requires", "Microsoft.Component.MSBuild", "-version", "[17.0,18.0)", "-latest", "-property", "installationPath"]),
        ...vswhere(["-products", "*", "-requires", "Microsoft.Component.MSBuild", "-latest", "-property", "installationPath"]),
    ];
    const native = hostPlatform() === "ARM64" ? "arm64" : "amd64";
    for (const root of roots) {
        for (const relative of [`MSBuild\\Current\\Bin\\${native}\\MSBuild.exe`, "MSBuild\\Current\\Bin\\MSBuild.exe"]) {
            const candidate = path.win32.join(root, relative);
            if (existsSync(candidate)) {
                return candidate;
            }
        }
    }
    throw new Error("MSBuild was not found. Install Visual Studio 2022 with the C++ desktop workload (and the WDK, for build-all).");
}

/**
 * The driver packages' post-build steps run Windows PowerShell. If PSModulePath lists
 * PowerShell 7's modules first (as it does when npm runs from pwsh), Windows PowerShell
 * fails to load Get-AuthenticodeSignature, so MSBuild gets the Windows PowerShell default.
 */
function windowsPowerShellModulePath(): string {
    return queryPowerShell<string>(
        "ConvertTo-Json -Compress -InputObject ((@((Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'WindowsPowerShell\\Modules'), " +
        "[Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')) | Where-Object { $_ }) -join ';')",
    );
}

/** Copies `base` with `overrides` set. Windows variable names ignore case, so a copy differing only in case is dropped. */
function withVariables(base: NodeJS.ProcessEnv, overrides: Readonly<Record<string, string>>): NodeJS.ProcessEnv {
    const names = new Set(Object.keys(overrides).map((name) => name.toLowerCase()));
    const env: NodeJS.ProcessEnv = {};
    for (const [name, value] of Object.entries(base)) {
        if (!names.has(name.toLowerCase())) {
            env[name] = value;
        }
    }
    return { ...env, ...overrides };
}

export type BuildOptions = {
    readonly repo: string;
    readonly scope: Scope;
    readonly configuration: Configuration;
    readonly platform: Platform;
    /** A PlatformToolset to use instead of the projects' v143, such as v145. */
    readonly toolset: string | undefined;
};

/** Builds AppSandbox.sln, or only its AppSandbox project, with MSBuild. */
export async function build({ repo, scope, configuration, platform, toolset }: BuildOptions): Promise<void> {
    const msbuild = findMSBuild();
    info(`MSBuild: ${msbuild}`);
    const env = withVariables(process.env, {
        // Stop the packaging project from signing and zipping a release during this build.
        ASB_SKIP_PACKAGE_PROJECT: "1",
        PSModulePath: windowsPowerShellModulePath(),
    });
    const code = await runInConsole(
        msbuild,
        [
            path.win32.join(repo, "AppSandbox.sln"),
            "/restore",
            // A solution-level project target also builds that project's solution dependencies.
            scope === "all" ? "/t:Build" : "/t:AppSandbox",
            `/p:Configuration=${configuration}`,
            `/p:Platform=${platform}`,
            // A local build doesn't need the WDK's Spectre-mitigated libraries, which are
            // often not installed.
            "/p:Driver_SpectreMitigation=false",
            "/m",
            "/v:minimal",
            "/nologo",
            ...(toolset === undefined ? [] : [`/p:PlatformToolset=${toolset}`]),
        ],
        env,
    );
    if (code !== 0) {
        throw new Error(`The build failed (MSBuild exit code ${code}).`);
    }
}
