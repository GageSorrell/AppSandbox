import { spawn, spawnSync } from "node:child_process";
import path from "node:path";

/** Windows PowerShell, which every supported version of Windows has. */
function windowsPowerShellPath(): string {
    const systemRoot = process.env["SystemRoot"] ?? "C:\\Windows";
    return path.win32.join(systemRoot, "System32", "WindowsPowerShell", "v1.0", "powershell.exe");
}

/**
 * Runs a Windows PowerShell command whose output is one JSON document, and returns
 * that document parsed. Throws if PowerShell fails or prints something that isn't JSON.
 */
export function queryPowerShell<T>(command: string): T {
    const result = spawnSync(
        windowsPowerShellPath(),
        ["-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command],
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

/** Runs a program and returns the lines it prints, or an empty list if it fails. */
export function outputLines(program: string, args: readonly string[]): string[] {
    const result = spawnSync(program, args, { encoding: "utf8", windowsHide: true });
    if (result.error !== undefined || result.status !== 0) {
        return [];
    }
    return result.stdout.split(/\r?\n/).map((line) => line.trim()).filter((line) => line !== "");
}

/**
 * Runs a program in this console and resolves to its exit code. Ctrl+C reaches the
 * program too, so this process waits for it to finish instead of exiting first.
 */
export function runInConsole(
    program: string,
    args: readonly string[],
    env: NodeJS.ProcessEnv = process.env,
): Promise<number> {
    return new Promise<number>((resolve, reject) => {
        const ignoreInterrupt = (): void => {};
        process.on("SIGINT", ignoreInterrupt);
        const child = spawn(program, args, { stdio: "inherit", env });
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
