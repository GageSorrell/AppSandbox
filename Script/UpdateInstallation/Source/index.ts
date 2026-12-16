/**
 * Builds AppSandbox from this repository, then updates this machine's AppSandbox
 * installation with the build (see findInstallation for how it is found, and when the
 * user is asked for it or asked to make a new one).
 *
 * Finding the installation and building happen here, without administrator rights.
 * Updating it is left to tools\UpdateLocalInstall.ps1 (run with -SkipBuild), which asks
 * for administrator rights, shuts down running VMs and AppSandbox, backs up and replaces
 * the installed files, starts AppSandbox again and updates each Windows VM's Guest Add-on.
 */
import { existsSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";
import { binDirectory, build, hostPlatform } from "./Build.ts";
import { appSandboxProcesses, findInstallation, isWithin } from "./Installation.ts";
import * as log from "./Log.ts";
import { preferredPowerShellPath, runInConsole } from "./PowerShell.ts";
import { isInteractive, PromptCancelled } from "./Prompts.ts";

const usage = `Usage: npm run update-installation [-- options]

Builds AppSandbox, then updates this machine's AppSandbox installation with the build.
The installation is the folder in LOCAL_INSTALL in .env. If that isn't set to an existing
folder, it is the folder of a running AppSandbox.exe or %ProgramFiles%\\AppSandbox; if
neither has AppSandbox, you are asked for the folder, and it is saved in .env. If the
folder has no installation, you are asked whether to install AppSandbox there. Nothing is
asked when an installation is found, or when this doesn't run in a terminal.

Options:
  --skip-build   Install the existing build in bin\\ instead of building first.
  --skip-guests  Update only the host installation, not the VMs' Guest Add-on.
  --help         Show this help.`;

/** Distribution\index.js is three folders below the repository root. */
const repo = path.win32.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..", "..");

async function main(): Promise<number> {
    const { values } = parseArgs({
        options: {
            "skip-build": { type: "boolean", default: false },
            "skip-guests": { type: "boolean", default: false },
            help: { type: "boolean", default: false },
        },
    });
    if (values.help) {
        log.info(usage);
        return 0;
    }
    if (process.platform !== "win32") {
        throw new Error("This package updates a Windows installation of AppSandbox, so it runs only on Windows.");
    }
    if (!existsSync(path.win32.join(repo, "AppSandbox.sln"))) {
        throw new Error(`Couldn't find the repository: there is no AppSandbox.sln in ${repo}.`);
    }

    const platform = hostPlatform();
    const bin = binDirectory(repo, platform);
    const processes = appSandboxProcesses();
    if (processes.some((p) => p.path !== null && isWithin(p.path, bin))) {
        throw new Error(`AppSandbox is running from the build output folder (${bin}), which the build overwrites. Close it, then try again.`);
    }

    // Any questions come before the build, so nobody has to wait for it to answer them.
    log.step("Looking for an AppSandbox installation");
    const installation = await findInstallation(repo, processes, isInteractive());
    switch (installation.kind) {
        case "existing":
            log.info(`Found ${installation.directory} (from ${installation.foundBy}).`);
            break;
        case "new":
            log.info(`AppSandbox will be installed in ${installation.directory}.`);
            break;
        case "none":
            log.info(`The build won't be installed. ${installation.reason}`);
            break;
    }

    if (values["skip-build"]) {
        log.step(`Using the existing build in ${bin} (--skip-build)`);
    } else {
        log.step(`Building AppSandbox (Release|${platform})`);
        await build(repo, platform);
    }

    if (installation.kind === "none") {
        log.step(`Done. The build is in ${bin}.`);
        return 0;
    }

    log.step(
        installation.kind === "new"
            ? "Installing AppSandbox (tools\\UpdateLocalInstall.ps1)"
            : "Updating the installation (tools\\UpdateLocalInstall.ps1)",
    );
    const args = [
        "-NoProfile",
        "-ExecutionPolicy",
        "Bypass",
        "-File",
        path.win32.join(repo, "tools", "UpdateLocalInstall.ps1"),
        "-InstallDirectory",
        installation.directory,
        "-SkipBuild",
    ];
    if (values["skip-guests"]) {
        args.push("-SkipGuests");
    }
    return runInConsole(preferredPowerShellPath(), args);
}

try {
    process.exitCode = await main();
} catch (error) {
    if (error instanceof PromptCancelled) {
        log.warn(error.message);
        process.exitCode = 130;
    } else {
        log.error(error instanceof Error ? error.message : String(error));
        process.exitCode = 1;
    }
}
