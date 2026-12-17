import { spawn, spawnSync } from "node:child_process";
import path from "node:path";

/** Windows PowerShell, which every supported version of Windows has. */
export function windowsPowerShellPath(): string {
    const systemRoot = process.env["SystemRoot"] ?? "C:\\Windows";
    return path.win32.join(systemRoot, "System32", "WindowsPowerShell", "v1.0", "powershell.exe");
}

/**
 * Windows PowerShell can't load its own modules (such as Get-AuthenticodeSignature's)
 * when PSModulePath lists PowerShell 7's modules first, as it does when npm runs from
 * pwsh. Scripts given to Windows PowerShell start with this line to avoid that.
 */
const machineModulePath = "$env:PSModulePath = [Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')";

/** Quotes text for a single-quoted PowerShell string. */
export function psQuote(text: string): string {
    return `'${text.replaceAll("'", "''")}'`;
}

function encoded(script: string): string {
    return Buffer.from(`${machineModulePath}\n${script}`, "utf16le").toString("base64");
}

/**
 * Runs a Windows PowerShell script whose output is one JSON document, and returns that
 * document parsed. Throws if PowerShell fails or prints something that isn't JSON.
 */
export function queryPowerShell<T>(script: string): T {
    const result = spawnSync(
        windowsPowerShellPath(),
        ["-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-EncodedCommand", encoded(script)],
        { encoding: "utf8", windowsHide: true },
    );
    if (result.error !== undefined) {
        throw new Error(`Couldn't run Windows PowerShell. ${result.error.message}`);
    }
    if (result.status !== 0) {
        throw new Error(`Windows PowerShell exited with code ${String(result.status)}. ${result.stderr.trim()}`);
    }
    try {
        return JSON.parse(result.stdout) as T;
    } catch {
        throw new Error(`Windows PowerShell printed something that isn't JSON: ${result.stdout.trim()}`);
    }
}

/** Runs a program and returns what it prints, or undefined if it can't start or fails. */
export function output(program: string, args: readonly string[]): string | undefined {
    const result = spawnSync(program, args, {
        encoding: "utf8",
        windowsHide: true,
        // vswhere's package lists run to several megabytes.
        maxBuffer: 256 * 1024 * 1024,
    });
    if (result.error !== undefined || result.status !== 0) {
        return undefined;
    }
    return result.stdout;
}

/**
 * Runs a program in this console and resolves to its exit code. Ctrl+C reaches the
 * program too, so this process waits for it to finish instead of exiting first.
 */
export function runInConsole(program: string, args: readonly string[]): Promise<number> {
    return new Promise<number>((resolve, reject) => {
        const ignoreInterrupt = (): void => {};
        process.on("SIGINT", ignoreInterrupt);
        const child = spawn(program, args, { stdio: "inherit" });
        child.on("error", (error) => {
            process.off("SIGINT", ignoreInterrupt);
            reject(new Error(`Couldn't start ${program}. ${error.message}`));
        });
        child.on("close", (code) => {
            process.off("SIGINT", ignoreInterrupt);
            resolve(code ?? 1);
        });
    });
}

/** Quotes one argument for a Windows command line. */
function commandLineArgument(arg: string): string {
    if (arg !== "" && !/[\s"]/.test(arg)) {
        return arg;
    }
    return `"${arg.replace(/(\\*)"/g, '$1$1\\"').replace(/(\\+)$/, "$1$1")}"`;
}

/**
 * Exit code when the program couldn't start with administrator rights, usually because
 * the user declined the prompt (ERROR_CANCELLED). PowerShell prints the reason.
 */
export const elevationFailed = 1223;

/**
 * Runs a program with administrator rights (Windows asks the user first), waits for it,
 * and resolves to its exit code, or `elevationFailed`.
 */
export function runElevated(program: string, args: readonly string[]): Promise<number> {
    const commandLine = args.map(commandLineArgument).join(" ");
    const script = [
        "try {",
        `    $p = Start-Process -FilePath ${psQuote(program)} -ArgumentList ${psQuote(commandLine)} -Verb RunAs -Wait -PassThru -ErrorAction Stop`,
        "    exit $p.ExitCode",
        "} catch {",
        "    [Console]::Error.WriteLine($_.Exception.Message)",
        `    exit ${String(elevationFailed)}`,
        "}",
    ].join("\n");
    return runInConsole(windowsPowerShellPath(), [
        "-NoProfile",
        "-NonInteractive",
        "-ExecutionPolicy",
        "Bypass",
        "-EncodedCommand",
        encoded(script),
    ]);
}
