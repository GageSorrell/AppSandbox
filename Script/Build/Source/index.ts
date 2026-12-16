/**
 * Builds AppSandbox from this repository with MSBuild.
 *
 *   npm run build       The AppSandbox project and what it depends on in AppSandbox.sln.
 *   npm run build-all   Every project in AppSandbox.sln, drivers included.
 */
import { existsSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";
import * as log from "./Log.ts";
import { binDirectory, build, hostPlatform, type Configuration, type Platform } from "./MSBuild.ts";

const usage = `Usage: npm run build [-- options]
       npm run build-all [-- options]

build builds the AppSandbox project and the projects it depends on in AppSandbox.sln:
AppSandboxCore, AppSandboxDrag, the guest agents and the NVIDIA shims. It doesn't need
the WDK.

build-all builds every project in AppSandbox.sln. It adds the VDD, VAD and SHM drivers
and their packages, iso-patch and AppSandboxPackage, whose signing and zipping step is
skipped. It needs the WDK.

Options:
  --all                  Build every project (what build-all passes).
  --configuration <c>    Debug or Release. Default: Release.
  --platform <p>         x64 or ARM64. Default: this machine's architecture.
  --toolset <t>          A C++ toolset to use instead of the projects' v143, such as v145
                         for Visual Studio 2026 without the VS 2022 build tools.
  --help                 Show this help.`;

/** Distribution\index.js is three folders below the repository root. */
const repo = path.win32.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..", "..");

function parseChoice<T extends string>(name: string, value: string, choices: readonly T[]): T {
    const match = choices.find((choice) => choice.toLowerCase() === value.toLowerCase());
    if (match === undefined) {
        throw new Error(`--${name} must be ${choices.join(" or ")}, not ${value}.`);
    }
    return match;
}

async function main(): Promise<number> {
    const { values } = parseArgs({
        options: {
            all: { type: "boolean", default: false },
            configuration: { type: "string", default: "Release" },
            platform: { type: "string" },
            toolset: { type: "string" },
            help: { type: "boolean", default: false },
        },
    });
    if (values.help) {
        log.info(usage);
        return 0;
    }
    if (process.platform !== "win32") {
        throw new Error("This package builds the Windows version of AppSandbox, so it runs only on Windows.");
    }
    if (!existsSync(path.win32.join(repo, "AppSandbox.sln"))) {
        throw new Error(`Couldn't find the repository: there is no AppSandbox.sln in ${repo}.`);
    }

    const configuration = parseChoice<Configuration>("configuration", values.configuration, ["Debug", "Release"]);
    const platform: Platform =
        values.platform === undefined ? hostPlatform() : parseChoice<Platform>("platform", values.platform, ["x64", "ARM64"]);
    const scope = values.all ? "all" : "app";
    const toolset = values.toolset;
    if (toolset !== undefined && !/^v\d{3}$/.test(toolset)) {
        throw new Error(`--toolset must look like v143 or v145, not ${toolset}.`);
    }

    log.step(
        scope === "all"
            ? `Building all of AppSandbox.sln (${configuration}|${platform})`
            : `Building AppSandbox (${configuration}|${platform})`,
    );
    await build({ repo, scope, configuration, platform, toolset });
    log.step(`Build succeeded: ${binDirectory(repo, configuration, platform)}`);
    return 0;
}

try {
    process.exitCode = await main();
} catch (error) {
    log.error(error instanceof Error ? error.message : String(error));
    process.exitCode = 1;
}
