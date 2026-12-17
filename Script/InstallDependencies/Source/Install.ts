/**
 * Installs what Detect.ts found missing. Visual Studio components go through the Visual
 * Studio Installer (or a new Visual Studio 2022 Build Tools install); the WDK goes through
 * Visual Studio's Windows Driver Kit component, with winget as the fallback. Each step
 * checks the machine again, so it does only what earlier steps left undone.
 */
import { mkdirSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";
import {
    detect,
    evaluate,
    newestSdk,
    targetInstance,
    vcToolsComponent,
    vsInstallerDirectory,
    type Machine,
    type Platform,
    type RequirementId,
    type Status,
    type VsInstance,
} from "./Detect.ts";
import * as log from "./Log.ts";
import { elevationFailed, psQuote, queryPowerShell, runElevated, runInConsole } from "./Process.ts";

const sdkComponent = "Microsoft.VisualStudio.Component.Windows11SDK.26100";
/** The VS 2022 (v143) build tools, as Visual Studio 2026 offers them. */
const v143Component = "Microsoft.VisualStudio.ComponentGroup.VC.Tools.143.x86.x64";
const buildToolsBootstrapper = "https://aka.ms/vs/17/release/vs_BuildTools.exe";
const wdkDownloadPage = "https://learn.microsoft.com/windows-hardware/drivers/download-the-wdk";

/** Visual Studio Installer exit codes that mean success; 3010 and 1641 also ask for a restart. */
const vsSuccess = new Set([0, 3010, 1641]);
const vsRestart = new Set([3010, 1641]);

export type Outcome = { readonly restartNeeded: boolean };

function status(machine: Machine, id: RequirementId): Status {
    const found = evaluate(machine).find((s) => s.id === id);
    if (found === undefined) {
        throw new Error(`No status for ${id}.`);
    }
    return found;
}

function checkVsExit(code: number, what: string): boolean {
    if (code === elevationFailed) {
        throw new Error(`${what} didn't start. It needs administrator rights.`);
    }
    if (!vsSuccess.has(code)) {
        throw new Error(`${what} failed (exit code ${String(code)}). The Visual Studio Installer's logs are in %TEMP%, named dd_*.log.`);
    }
    return vsRestart.has(code);
}

/** Adds components to an existing Visual Studio instance. Resolves to true if Windows must restart. */
async function addComponents(vs: VsInstance, components: readonly string[]): Promise<boolean> {
    log.step(`Adding to ${vs.name}: ${components.join(", ")}`);
    log.info("The Visual Studio Installer asks for administrator rights, then shows its progress. Close Visual Studio first.");
    const code = await runElevated(path.win32.join(vsInstallerDirectory(), "setup.exe"), [
        "modify",
        "--installPath",
        vs.path,
        ...components.flatMap((c) => ["--add", c]),
        "--passive",
        "--norestart",
    ]);
    return checkVsExit(code, "The Visual Studio Installer");
}

/** Downloads the Build Tools bootstrapper and checks that Microsoft signed it. */
async function downloadBootstrapper(): Promise<string> {
    log.step(`Downloading ${buildToolsBootstrapper}`);
    const response = await fetch(buildToolsBootstrapper);
    if (!response.ok) {
        throw new Error(`Couldn't download the Visual Studio Build Tools (HTTP ${String(response.status)}).`);
    }
    const directory = path.win32.join(os.tmpdir(), "AppSandbox-InstallDependencies");
    mkdirSync(directory, { recursive: true });
    const file = path.win32.join(directory, "vs_BuildTools.exe");
    writeFileSync(file, Buffer.from(await response.arrayBuffer()));
    const signature = queryPowerShell<{ status: string; subject: string }>(
        `$s = Get-AuthenticodeSignature -LiteralPath ${psQuote(file)}\n` +
            "ConvertTo-Json -Compress @{ status = [string]$s.Status; subject = [string]$s.SignerCertificate.Subject }",
    );
    if (signature.status !== "Valid" || !/\bO=Microsoft Corporation\b/.test(signature.subject)) {
        throw new Error(`The downloaded ${file} isn't signed by Microsoft (${signature.status}, ${signature.subject}). It was not run.`);
    }
    return file;
}

/** Installs Visual Studio 2022 Build Tools with `components`. Resolves to true if Windows must restart. */
async function installBuildTools(components: readonly string[]): Promise<boolean> {
    const bootstrapper = await downloadBootstrapper();
    log.step(`Installing Visual Studio 2022 Build Tools with ${components.join(", ")}`);
    log.info("The installer asks for administrator rights, then shows its progress. This can take a while.");
    const code = await runElevated(bootstrapper, [
        ...components.flatMap((c) => ["--add", c]),
        "--passive",
        "--wait",
        "--norestart",
    ]);
    return checkVsExit(code, "The Visual Studio Build Tools installer");
}

/** Step 1: the C++ build tools and the Windows SDK, in one Visual Studio Installer run. */
async function installCpp(selected: ReadonlySet<RequirementId>, platform: Platform): Promise<boolean> {
    const machine = detect(platform);
    const msvc = selected.has("msvc") && !status(machine, "msvc").ok;
    const sdk = selected.has("sdk") && !status(machine, "sdk").ok;
    if (!msvc && !sdk) {
        return false;
    }
    const vs = targetInstance(machine);
    if (vs === undefined) {
        // A new install always gets the C++ tools and an SDK: the build needs both.
        return installBuildTools(["Microsoft.VisualStudio.Workload.VCTools", vcToolsComponent(platform), sdkComponent]);
    }
    const components: string[] = [];
    if (msvc) {
        components.push("Microsoft.Component.MSBuild", vcToolsComponent(platform));
        if (platform === "x64" && vs.major >= 18) {
            components.push(v143Component);
        }
    }
    if (sdk) {
        components.push(sdkComponent);
    }
    return addComponents(vs, components);
}

/**
 * Step 2: the WDK through Visual Studio's Windows Driver Kit component, which adds the
 * driver toolsets (and, in newer Visual Studio versions, the kit itself). Step 3: if the
 * kit for the newest SDK is still missing, winget's WDK package for that SDK.
 */
async function installWdk(platform: Platform): Promise<boolean> {
    let machine = detect(platform);
    if (status(machine, "wdk").ok) {
        return false;
    }
    const vs = targetInstance(machine);
    if (vs === undefined) {
        throw new Error("The WDK needs Visual Studio with the C++ build tools. Install those first.");
    }
    let restart = false;
    const component = vs.buildTools ? "Component.Microsoft.Windows.DriverKit.BuildTools" : "Component.Microsoft.Windows.DriverKit";
    if (!vs.components.has(component)) {
        try {
            restart = await addComponents(vs, [component]);
        } catch (error) {
            log.warn(`${error instanceof Error ? error.message : String(error)} Trying winget next.`);
        }
        machine = detect(platform);
        if (status(machine, "wdk").ok) {
            return restart;
        }
    }

    const sdk = newestSdk(machine);
    if (sdk === undefined) {
        throw new Error("The WDK needs a Windows SDK. Install that first.");
    }
    if (!machine.wdkVersions.includes(sdk)) {
        const build = sdk.split(".")[2] ?? "";
        const id = `Microsoft.WindowsWDK.10.0.${build}`;
        if (!machine.winget) {
            throw new Error(`winget isn't available, so the WDK for SDK ${sdk} wasn't installed. Download it from ${wdkDownloadPage}.`);
        }
        log.step(`Installing the WDK for SDK ${sdk} with winget (${id})`);
        const code = await runInConsole("winget.exe", [
            "install",
            "--id",
            id,
            "--exact",
            "--source",
            "winget",
            "--accept-package-agreements",
            "--accept-source-agreements",
        ]);
        if (code !== 0) {
            throw new Error(
                `winget couldn't install ${id} (exit code ${String(code)}). The WDK must match the newest SDK (${sdk}). Download it from ${wdkDownloadPage}.`,
            );
        }
    }
    return restart;
}

export async function install(selected: ReadonlySet<RequirementId>, platform: Platform): Promise<Outcome> {
    let restartNeeded = false;
    if (selected.has("msvc") || selected.has("sdk")) {
        restartNeeded = (await installCpp(selected, platform)) || restartNeeded;
    }
    if (selected.has("wdk")) {
        restartNeeded = (await installWdk(platform)) || restartNeeded;
    }
    return { restartNeeded };
}
