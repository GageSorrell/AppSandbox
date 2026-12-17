import { styleText } from "node:util";

function time(): string {
    return new Date().toTimeString().slice(0, 8);
}

/** Matches the step lines of the Build and UpdateInstallation scripts. */
export function step(message: string): void {
    console.log(styleText("cyan", `==> [${time()}] ${message}`));
}

export function info(message: string): void {
    console.log(message);
}

export function warn(message: string): void {
    console.log(styleText("yellow", `WARNING: ${message}`));
}

export function error(message: string): void {
    console.error(styleText("red", `ERROR: ${message}`));
}
