import { NodeServices } from "@effect/platform-node";
import { Effect, Option } from "effect";
import { Prompt } from "effect/cli";

/**
 * True when a person can answer prompts: standard input and output are both a
 * terminal, the terminal isn't "dumb", and this isn't a CI run.
 */
export function isInteractive(): boolean {
    const ci = process.env["CI"];
    return (
        process.stdin.isTTY === true &&
        process.stdout.isTTY === true &&
        process.env["TERM"] !== "dumb" &&
        (ci === undefined || ci === "" || ci === "0" || ci.toLowerCase() === "false")
    );
}

/** Thrown when the user quits a prompt (Ctrl+C). */
export class PromptCancelled extends Error {
    constructor() {
        super("Cancelled. Nothing was built or changed.");
    }
}

async function run<A>(prompt: Prompt.Prompt<A>): Promise<A> {
    const answer = await Effect.runPromise(
        Prompt.run(prompt).pipe(Effect.option, Effect.provide(NodeServices.layer)),
    );
    if (Option.isNone(answer)) {
        throw new PromptCancelled();
    }
    return answer.value;
}

/**
 * Asks for a folder path. `validate` returns an error message for a path it rejects,
 * or undefined to accept it.
 */
export function askForPath(message: string, validate: (value: string) => string | undefined): Promise<string> {
    return run(
        Prompt.String({
            message,
            validate: (value) => {
                const problem = validate(value);
                return problem === undefined ? Effect.succeed(value) : Effect.fail(problem);
            },
        }),
    );
}

/** Asks a yes/no question whose default answer is yes. */
export function confirm(message: string): Promise<boolean> {
    return run(Prompt.Confirm({ message, initial: true }));
}
