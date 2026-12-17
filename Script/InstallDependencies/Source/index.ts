/**
 * Checks this machine for the tools that build AppSandbox, and installs the missing ones.
 *
 *   npm run install-dependencies                Check, then ask what to install.
 *   npm run install-dependencies -- --all       Also require the WDK, for npm run build-all.
 *   npm run install-dependencies -- --yes       Install what's missing without asking.
 *   npm run install-dependencies -- --check     Only check. Exits with 1 if something is missing.
 */
import { NodeRuntime, NodeServices } from "@effect/platform-node";
import { Effect, Option } from "effect";
import { CliError, Command, Flag, Prompt } from "effect/cli";
import { styleText } from "node:util";
import { detect, evaluate, hostPlatform, type Platform, type RequirementId, type Status } from "./Detect.ts";
import { install } from "./Install.ts";
import * as log from "./Log.ts";

/**
 * True when a person can answer prompts: standard input and output are both a
 * terminal, the terminal isn't "dumb", and this isn't a CI run.
 */
function isInteractive(): boolean {
    const ci = process.env["CI"];
    return (
        process.stdin.isTTY === true &&
        process.stdout.isTTY === true &&
        process.env["TERM"] !== "dumb" &&
        (ci === undefined || ci === "" || ci === "0" || ci.toLowerCase() === "false")
    );
}

/** A failure to show the user as is, with exit code 1. */
function fail(message: string): Effect.Effect<never, CliError.UserError> {
    return Effect.fail(new CliError.UserError({ cause: new Error(message), userMessage: message }));
}

/** True when the run must have `status` for the build it is checking for. */
function isRequired(status: Status, all: boolean): boolean {
    return status.neededFor === "build" || all;
}

function printStatuses(statuses: readonly Status[], all: boolean): void {
    const label = (s: Status): string => (s.neededFor === "build-all" ? `${s.title} (build-all only)` : s.title);
    const width = Math.max(...statuses.map((s) => label(s).length));
    for (const s of statuses) {
        const mark = s.ok
            ? styleText("green", "found  ")
            : isRequired(s, all)
              ? styleText("red", "missing")
              : styleText("yellow", "missing");
        log.info(`  ${mark}  ${label(s).padEnd(width)}  ${s.detail}`);
    }
}

function check(platform: Platform, all: boolean): Status[] {
    log.step(`Checking this machine for the tools that build AppSandbox (${platform})`);
    const statuses = evaluate(detect(platform));
    printStatuses(statuses, all);
    return statuses;
}

/** Asks which missing tools to install. None means the user quit the prompt. */
function choose(
    missing: readonly Status[],
    all: boolean,
): Effect.Effect<Option.Option<ReadonlySet<RequirementId>>, never, Prompt.Environment> {
    return Effect.gen(function* () {
        const picked = yield* Prompt.run(
            Prompt.MultiSelect({
                message: "Install these? (Space toggles, Enter accepts)",
                choices: missing.map((s) => ({
                    title: s.neededFor === "build-all" ? `${s.title} (build-all only)` : s.title,
                    value: s.id,
                    description: s.detail,
                    selected: isRequired(s, all),
                })),
            }),
        ).pipe(Effect.option);
        if (Option.isNone(picked) || picked.value.length === 0) {
            return Option.map(picked, () => new Set<RequirementId>());
        }
        const go = yield* Prompt.run(
            Prompt.Confirm({
                message: "The installers ask for administrator rights and can take a while. Start now?",
                initial: true,
            }),
        ).pipe(Effect.option);
        return Option.isSome(go) && go.value ? Option.some(new Set(picked.value)) : Option.none();
    });
}

const command = Command.make(
    "install-dependencies",
    {
        all: Flag.Boolean("all").pipe(
            Flag.withDefault(false),
            Flag.withDescription("Also require the Windows Driver Kit, which npm run build-all needs."),
        ),
        yes: Flag.Boolean("yes").pipe(
            Flag.withDefault(false),
            Flag.withAlias("y"),
            Flag.withDescription("Install everything that's missing without asking."),
        ),
        check: Flag.Boolean("check").pipe(
            Flag.withDefault(false),
            Flag.withDescription("Only check. Exit with code 1 if something required is missing."),
        ),
        platform: Flag.Literals("platform", ["x64", "ARM64"]).pipe(
            Flag.optional,
            Flag.withDescription("The platform to build for. Default: this machine's architecture."),
        ),
    },
    (flags) =>
        Effect.gen(function* () {
            if (process.platform !== "win32") {
                return yield* fail("This checks the tools for the Windows build, so it runs only on Windows.");
            }
            const platform = Option.getOrElse(flags.platform, hostPlatform);
            const statuses = check(platform, flags.all);
            const required = statuses.filter((s) => !s.ok && isRequired(s, flags.all));
            const offered = statuses.filter((s) => !s.ok && s.installable);

            if (required.length === 0 && offered.length === 0) {
                log.step("Everything needed to build AppSandbox is installed.");
                return;
            }
            const manual = required.filter((s) => !s.installable);
            if (manual.length > 0 && offered.length === 0) {
                return yield* fail(`Install these yourself, then run this again: ${manual.map((s) => s.title).join(", ")}.`);
            }
            if (flags.check) {
                if (required.length > 0) {
                    return yield* fail(`Missing: ${required.map((s) => s.title).join(", ")}. Run without --check to install them.`);
                }
                log.step("Everything needed for npm run build is installed. Pass --all to require the WDK too.");
                return;
            }

            let selected: ReadonlySet<RequirementId>;
            if (flags.yes) {
                selected = new Set(offered.filter((s) => isRequired(s, flags.all)).map((s) => s.id));
            } else if (isInteractive()) {
                const answer = yield* choose(offered, flags.all);
                if (Option.isNone(answer)) {
                    return yield* fail("Cancelled. Nothing was installed.");
                }
                selected = answer.value;
            } else {
                return yield* fail(
                    `Missing: ${offered.map((s) => s.title).join(", ")}. Run with --yes to install them, or run this in a terminal to choose.`,
                );
            }
            if (selected.size === 0) {
                log.info("Nothing selected, so nothing was installed.");
            } else {
                const outcome = yield* Effect.tryPromise({
                    try: () => install(selected, platform),
                    catch: (error) =>
                        new CliError.UserError({
                            cause: error,
                            userMessage: error instanceof Error ? error.message : String(error),
                        }),
                });
                const after = check(platform, flags.all);
                if (outcome.restartNeeded) {
                    log.warn("Restart Windows to finish the installation.");
                }
                const still = after.filter((s) => !s.ok && (isRequired(s, flags.all) || selected.has(s.id)));
                if (still.length > 0) {
                    return yield* fail(`Still missing: ${still.map((s) => s.title).join(", ")}. See the details above.`);
                }
                log.step("Done. Build with npm run build" + (selected.has("wdk") || flags.all ? " or npm run build-all." : "."));
                return;
            }
            if (required.length > 0) {
                return yield* fail(`Still missing: ${required.map((s) => s.title).join(", ")}.`);
            }
        }),
).pipe(Command.withDescription("Check this machine for the tools that build AppSandbox, and install the missing ones."));

Command.run(command, { version: "1.0.0" }).pipe(Effect.provide(NodeServices.layer), NodeRuntime.runMain);
