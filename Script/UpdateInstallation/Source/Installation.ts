import { existsSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import path from "node:path";
import * as log from "./Log.ts";
import { queryPowerShell } from "./PowerShell.ts";
import { askForPath, confirm } from "./Prompts.ts";

export type Installation =
    /** AppSandbox is installed in `directory`. */
    | { readonly kind: "existing"; readonly directory: string; readonly foundBy: string }
    /** `directory` is empty, and the user agreed to install AppSandbox there. */
    | { readonly kind: "new"; readonly directory: string }
    /** Nothing will be installed. */
    | { readonly kind: "none"; readonly reason: string };

export type AppSandboxProcess = { readonly id: number; readonly path: string | null };

const variable = "LOCAL_INSTALL";

/** True when `child` is `parent` or inside it. Windows paths compare case-insensitively. */
export function isWithin(child: string, parent: string): boolean {
    const c = path.win32.resolve(child).replace(/\\+$/, "").toLowerCase();
    const p = path.win32.resolve(parent).replace(/\\+$/, "").toLowerCase();
    return c === p || c.startsWith(p + "\\");
}

/** Matches NAME=value lines the same way tools\UpdateLocalInstall.ps1 reads them. */
const dotEnvLine = /^\s*(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.*)$/;

/** Returns LOCAL_INSTALL from .env, or undefined if the file or the variable is missing. */
function readLocalInstall(envFile: string): string | undefined {
    if (!existsSync(envFile)) {
        return undefined;
    }
    let found: string | undefined;
    for (const raw of readFileSync(envFile, "utf8").split(/\r?\n/)) {
        const line = raw.trim();
        const match = line.startsWith("#") ? null : dotEnvLine.exec(line);
        if (match === null || match[1] !== variable) {
            continue;
        }
        const value = (match[2] ?? "").trim();
        const quoted = /^"(.*)"$/.exec(value) ?? /^'(.*)'$/.exec(value);
        found = quoted !== null ? (quoted[1] ?? "") : value.replace(/\s+#.*$/, "").trim();
    }
    return found;
}

/** Sets LOCAL_INSTALL in .env, creating the file if needed and keeping its other lines. */
function saveLocalInstall(envFile: string, directory: string): void {
    // An unquoted value ends at " #", which starts a comment.
    const line = `${variable}=${/\s#/.test(directory) ? `"${directory}"` : directory}`;
    if (!existsSync(envFile)) {
        writeFileSync(envFile, line + "\r\n", "utf8");
        return;
    }
    const text = readFileSync(envFile, "utf8");
    const eol = text.includes("\r\n") ? "\r\n" : "\n";
    const lines = text.split(/\r?\n/);
    if (lines.at(-1) === "") {
        lines.pop();
    }
    let replaced = false;
    const updated: string[] = [];
    for (const current of lines) {
        const match = current.trim().startsWith("#") ? null : dotEnvLine.exec(current);
        if (match !== null && match[1] === variable) {
            if (!replaced) {
                updated.push(line);
                replaced = true;
            }
            continue;
        }
        updated.push(current);
    }
    if (!replaced) {
        updated.push(line);
    }
    writeFileSync(envFile, updated.join(eol) + eol, "utf8");
}

/** Expands %NAME% references, leaving unknown ones as they are. */
function expandEnvironmentVariables(value: string): string {
    return value.replace(/%([^%]+)%/g, (whole, name: string) => {
        const key = Object.keys(process.env).find((k) => k.toLowerCase() === name.toLowerCase());
        return key !== undefined ? (process.env[key] ?? whole) : whole;
    });
}

/**
 * Turns a typed or configured path into a full directory path, or returns why it
 * can't be an installation folder. Surrounding quotes, as Explorer's "Copy as path"
 * adds, are removed.
 */
function checkDirectory(raw: string, repo: string): { directory: string } | { problem: string } {
    const value = expandEnvironmentVariables(raw.trim().replace(/^"(.*)"$/, "$1")).trim();
    if (value === "") {
        return { problem: "Enter a folder path." };
    }
    if (/^(\\\\|\/\/)/.test(value)) {
        return { problem: "That is a network path. AppSandbox must be installed on a local drive." };
    }
    if (!/^[A-Za-z]:[\\/]/.test(value)) {
        return { problem: "Enter a full path that starts with a drive letter, such as C:\\Program Files\\AppSandbox." };
    }
    const directory = path.win32.resolve(value).replace(/\\+$/, "");
    if (directory.length <= 2) {
        return { problem: `That is a drive root. Use a folder, such as ${directory}\\AppSandbox.` };
    }
    if (isWithin(directory, repo)) {
        return { problem: `That is inside this repository (${repo}). Install AppSandbox somewhere else.` };
    }
    let isDirectory = false;
    try {
        isDirectory = statSync(directory).isDirectory();
    } catch {
        return { problem: `${directory} doesn't exist. Create the folder first.` };
    }
    if (!isDirectory) {
        return { problem: `${directory} is a file, not a folder.` };
    }
    return { directory };
}

function hasExecutable(directory: string): boolean {
    const exe = path.win32.join(directory, "AppSandbox.exe");
    return existsSync(exe) && statSync(exe).isFile();
}

function isEmpty(directory: string): boolean {
    return readdirSync(directory).length === 0;
}

/**
 * Lists running AppSandbox.exe processes. `path` is null when Windows won't say, for
 * example for an elevated process seen from one that isn't.
 */
export function appSandboxProcesses(): AppSandboxProcess[] {
    return queryPowerShell<AppSandboxProcess[]>(
        "ConvertTo-Json -Compress -InputObject @(Get-CimInstance Win32_Process -Filter \"Name = 'AppSandbox.exe'\" | " +
        "ForEach-Object { [pscustomobject]@{ id = [int]$_.ProcessId; path = $_.ExecutablePath } })",
    );
}

/** Looks for an installation in a running AppSandbox.exe from outside the repository, then in %ProgramFiles%\AppSandbox. */
function detectInstallation(repo: string, processes: readonly AppSandboxProcess[]): Installation | undefined {
    for (const p of processes) {
        if (p.path !== null && !isWithin(p.path, repo)) {
            return { kind: "existing", directory: path.win32.dirname(p.path), foundBy: `running AppSandbox (process ${p.id})` };
        }
    }
    const programFiles = process.env["ProgramW6432"] ?? process.env["ProgramFiles"] ?? "C:\\Program Files";
    const standard = path.win32.join(programFiles, "AppSandbox");
    if (hasExecutable(standard)) {
        return { kind: "existing", directory: standard, foundBy: "the standard location" };
    }
    return undefined;
}

/** For LOCAL_INSTALL's folder, which has no installation: asks whether to install there. */
async function offerNewInstallation(directory: string, interactive: boolean): Promise<Installation> {
    if (!isEmpty(directory)) {
        throw new Error(
            `${variable} in .env is ${directory}, which isn't empty and has no AppSandbox installation. ` +
            `Set ${variable} to the installation's folder or to an empty folder.`,
        );
    }
    if (!interactive) {
        return {
            kind: "none",
            reason: `${directory} (${variable} in .env) has no AppSandbox installation. Run this in a terminal to be asked whether to install AppSandbox there.`,
        };
    }
    if (await confirm(`AppSandbox isn't installed in ${directory}. Install it there?`)) {
        return { kind: "new", directory };
    }
    return { kind: "none", reason: `You chose not to install AppSandbox in ${directory}.` };
}

/**
 * Finds this machine's AppSandbox installation. Asks nothing when one is found.
 *
 *   1. LOCAL_INSTALL in the repository's .env, if it names an existing folder. If that
 *      folder has no installation, asks whether to install AppSandbox there.
 *   2. Otherwise a running AppSandbox.exe that isn't from this repository, or
 *      %ProgramFiles%\AppSandbox.
 *   3. Otherwise asks for the installation folder, saves it as LOCAL_INSTALL in .env,
 *      and goes on as in 1.
 *
 * When `interactive` is false, nothing is asked, and steps 1 and 3 install nothing.
 */
export async function findInstallation(
    repo: string,
    processes: readonly AppSandboxProcess[],
    interactive: boolean,
): Promise<Installation> {
    const envFile = path.win32.join(repo, ".env");
    const configured = readLocalInstall(envFile);
    let envProblem: string;
    if (configured === undefined || configured.trim() === "") {
        envProblem = existsSync(envFile) ? `${variable} isn't set in ${envFile}.` : `There is no .env file at ${envFile}.`;
    } else {
        const checked = checkDirectory(configured, repo);
        if ("directory" in checked) {
            if (hasExecutable(checked.directory)) {
                return { kind: "existing", directory: checked.directory, foundBy: `${variable} in .env` };
            }
            return offerNewInstallation(checked.directory, interactive);
        }
        envProblem = `${variable} in .env is ${configured}, which can't be used: ${checked.problem}`;
    }

    const detected = detectInstallation(repo, processes);
    if (detected !== undefined) {
        return detected;
    }

    if (!interactive) {
        return {
            kind: "none",
            reason: `${envProblem} AppSandbox also isn't running or in %ProgramFiles%\\AppSandbox. Set ${variable} to the installation's folder.`,
        };
    }

    log.info(envProblem);
    const answer = await askForPath(
        "Where is AppSandbox installed? (For a new installation, enter an empty folder.)",
        (value) => {
            const checked = checkDirectory(value, repo);
            if ("problem" in checked) {
                return checked.problem;
            }
            if (!hasExecutable(checked.directory) && !isEmpty(checked.directory)) {
                return "That folder isn't empty and has no AppSandbox installation. Enter the installation's folder or an empty one.";
            }
            return undefined;
        },
    );
    const checked = checkDirectory(answer, repo);
    if ("problem" in checked) {
        throw new Error(checked.problem);
    }
    saveLocalInstall(envFile, checked.directory);
    log.info(`Saved ${variable}=${checked.directory} in ${envFile}.`);
    if (hasExecutable(checked.directory)) {
        return { kind: "existing", directory: checked.directory, foundBy: `${variable} in .env` };
    }
    return offerNewInstallation(checked.directory, interactive);
}
