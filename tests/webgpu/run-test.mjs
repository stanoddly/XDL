// Runs the built test page in headless Chromium with WebGPU enabled and relays its console until the test reports PASSED or FAILED.
// It runs the page twice, the second time with float32-filterable and the texture-formats tiers hidden from the adapter.
// Usage: node tests/webgpu/run-test.mjs [build-dir]   (needs playwright-core resolvable from build/node, see run-test.sh)
import { createServer } from "node:http";
import { readFile } from "node:fs/promises";
import { createRequire } from "node:module";
import { existsSync, readdirSync } from "node:fs";
import path from "node:path";
import os from "node:os";

const repoRoot = path.join(path.dirname(new URL(import.meta.url).pathname), "..", "..");
const outDir = path.resolve(process.argv[2] ?? path.join(repoRoot, "build", "webgpu-test"));
const timeoutMs = Number(process.env.XDL_TEST_TIMEOUT_MS ?? 60000);

const require = createRequire(path.join(repoRoot, "build", "node", "package.json"));
const { chromium } = require("playwright-core");

function findChromium() {
    if (process.env.XDL_CHROMIUM) {
        return process.env.XDL_CHROMIUM;
    }
    const cache = path.join(os.homedir(), ".cache", "ms-playwright");
    if (existsSync(cache)) {
        const dirs = readdirSync(cache).filter(d => d.startsWith("chromium-")).sort();
        for (const dir of dirs.reverse()) {
            const candidate = path.join(cache, dir, "chrome-linux64", "chrome");
            if (existsSync(candidate)) {
                return candidate;
            }
        }
    }
    return undefined;
}

const types = { ".html": "text/html", ".js": "text/javascript", ".wasm": "application/wasm" };
const server = createServer(async (req, res) => {
    if (req.url === "/favicon.ico") {
        res.writeHead(204);
        res.end();
        return;
    }
    const file = path.join(outDir, path.normalize(req.url === "/" ? "/test.html" : req.url));
    try {
        const body = await readFile(file);
        res.writeHead(200, { "Content-Type": types[path.extname(file)] ?? "application/octet-stream" });
        res.end(body);
    } catch {
        res.writeHead(404);
        res.end();
    }
});
await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
const url = `http://127.0.0.1:${server.address().port}/test.html`;

const browser = await chromium.launch({
    headless: true,
    executablePath: findChromium(),
    args: ["--no-sandbox", "--enable-unsafe-webgpu", "--enable-features=Vulkan", "--use-angle=vulkan", "--ignore-gpu-blocklist"],
});
// The second run hides these from the adapter, as on a device without them. Tier 2 implies tier 1, so it is hidden too.
const hiddenFeatures = ["float32-filterable", "texture-formats-tier1", "texture-formats-tier2"];

function hideFeatures(hidden) {
    if (!globalThis.GPUAdapter) {
        return;
    }
    globalThis.xdlHiddenFeatures = hidden;
    const featuresGetter = Object.getOwnPropertyDescriptor(GPUAdapter.prototype, "features").get;
    Object.defineProperty(GPUAdapter.prototype, "features", {
        get() {
            return new Set([...featuresGetter.call(this)].filter(feature => !hidden.includes(feature)));
        },
    });
    const requestDevice = GPUAdapter.prototype.requestDevice;
    GPUAdapter.prototype.requestDevice = function (descriptor) {
        const requiredFeatures = [...(descriptor?.requiredFeatures ?? [])].filter(feature => !hidden.includes(feature));
        return requestDevice.call(this, { ...descriptor, requiredFeatures });
    };
}

// Runs the test in a fresh page and returns whether it reported PASSED.
async function run(name, hidden) {
    console.log(`run-test: ${name}`);
    const page = await browser.newPage({ viewport: { width: 256, height: 256 } });
    if (hidden) {
        await page.addInitScript(hideFeatures, hidden);
    }

    let verdict = false;
    const done = new Promise(resolve => {
        page.on("console", message => {
            const text = message.text();
            console.log(text);
            if (/^XDL WebGPU test (PASSED|FAILED)$/.test(text)) {
                verdict = text.endsWith("PASSED");
                resolve(true);
            }
        });
        page.on("pageerror", error => {
            console.log(`pageerror: ${error.message}`);
        });
    });

    await page.goto(url);
    let timer;
    const timeout = new Promise(resolve => {
        timer = setTimeout(() => resolve(false), timeoutMs);
    });
    if (!(await Promise.race([done, timeout]))) {
        console.log(`run-test: no verdict after ${timeoutMs} ms`);
    }
    clearTimeout(timer);

    await page.screenshot({ path: path.join(outDir, `screenshot-${name}.png`) });
    await page.close();
    return verdict;
}

const passedWithAllFeatures = await run("all-features", null);
const passedWithHiddenFeatures = await run("hidden-features", hiddenFeatures);
await browser.close();
server.close();
process.exit(passedWithAllFeatures && passedWithHiddenFeatures ? 0 : 1);
