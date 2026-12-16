import { spawnSync } from "node:child_process";
import { existsSync } from "node:fs";
import path from "node:path";
import { info } from "./Log.ts";
import { queryPowerShell, runInConsole } from "./PowerShell.ts";

export type Platform = "x64" | "ARM64";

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

/** Where a Release build for `platform` puts its output. */
export function binDirectory(repo: string, platform: Platform): string {
    return path.win32.join(repo, "bin", platform === "ARM64" ? "Release-ARM64" : "Release");
}

function vswhere(args: readonly string[]): string[] {
    const programFilesX86 = process.env["ProgramFiles(x86)"] ?? "C:\\Program Files (x86)";
    const exe = path.win32.join(programFilesX86, "Microsoft Visual Studio", "Installer", "vswhere.exe");
    if (!existsSync(exe)) {
        throw new Error("Visual Studio was not found (vswhere.exe is missing).");
    }
    const result = spawnSync(exe, args, { encoding: "utf8", windowsHide: true });
    if (result.error !== undefined || result.status !== 0) {
        return [];
    }
    return result.stdout.split(/\r?\n/).map((line) => line.trim()).filter((line) => line !== "");
}

function findMSBuild(platform: Platform): string {
    // The projects use the Visual Studio 2022 (v143) toolset, so prefer a VS 2022 install.
    const roots = [
        ...vswhere(["-products", "*", "-requires", "Microsoft.Component.MSBuild", "-version", "[17.0,18.0)", "-latest", "-property", "installationPath"]),
        ...vswhere(["-products", "*", "-requires", "Microsoft.Component.MSBuild", "-latest", "-property", "installationPath"]),
    ];
    const native = platform === "ARM64" ? "arm64" : "amd64";
    for (const root of roots) {
        for (const relative of [`MSBuild\\Current\\Bin\\${native}\\MSBuild.exe`, "MSBuild\\Current\\Bin\\MSBuild.exe"]) {
            const candidate = path.win32.join(root, relative);
            if (existsSync(candidate)) {
                return candidate;
            }
        }
    }
    throw new Error("MSBuild was not found. Install Visual Studio 2022 with the C++ desktop workload and the WDK.");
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

/** Builds AppSandbox.sln (Release) the same way tools\UpdateLocalInstall.ps1 does. */
export async function build(repo: string, platform: Platform): Promise<void> {
    const msbuild = findMSBuild(platform);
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
            "/t:Build",
            "/p:Configuration=Release",
            `/p:Platform=${platform}`,
            // A local build doesn't need the WDK's Spectre-mitigated libraries, which are
            // often not installed.
            "/p:Driver_SpectreMitigation=false",
            "/m",
            "/v:minimal",
            "/nologo",
        ],
        env,
    );
    if (code !== 0) {
        throw new Error(`The build failed (MSBuild exit code ${code}).`);
    }
    info(`Build succeeded: ${binDirectory(repo, platform)}`);
}
