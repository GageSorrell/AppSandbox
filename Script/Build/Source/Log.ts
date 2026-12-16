import { styleText } from "node:util";

function time(): string {
    return new Date().toTimeString().slice(0, 8);
}

export function step(message: string): void {
    console.log(styleText("cyan", `==> [${time()}] ${message}`));
}

export function info(message: string): void {
    console.log(message);
}

export function error(message: string): void {
    console.error(styleText("red", `ERROR: ${message}`));
}
