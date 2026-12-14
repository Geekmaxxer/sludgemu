import { readdirSync, readFileSync, statSync } from "node:fs";
import { join, extname, relative } from "node:path";

// Strict bundle budget, enforced on every production build (npm run build
// and the Tauri beforeBuildCommand both run this). Sizes are raw bytes on
// disk in dist/assets. Raise a budget only with a recorded reason.
const BUDGETS = {
  jsTotal: 600_000,
  jsSingle: 450_000,
  cssTotal: 120_000,
  fontTotal: 700_000,
  otherTotal: 2_000_000,
};

const distAssets = join(process.cwd(), "dist", "assets");
let files = [];
try {
  files = readdirSync(distAssets);
} catch {
  console.error("check-bundle: dist/assets not found; run vite build first.");
  process.exit(1);
}

let jsTotal = 0;
let jsSingleMax = 0;
let cssTotal = 0;
let fontTotal = 0;
let otherTotal = 0;
const rows = [];

for (const name of files) {
  const path = join(distAssets, name);
  if (!statSync(path).isFile()) continue;
  const size = statSync(path).size;
  const ext = extname(name).toLowerCase();
  rows.push([relative(process.cwd(), path), size]);
  if (ext === ".js") {
    jsTotal += size;
    jsSingleMax = Math.max(jsSingleMax, size);
  } else if (ext === ".css") {
    cssTotal += size;
  } else if ([".woff2", ".woff", ".ttf", ".otf"].includes(ext)) {
    fontTotal += size;
  } else {
    otherTotal += size;
  }
}

// No CDN / remote references in the built UI (the SVG XML namespace is the
// one allowed http identifier; it is never fetched).
// Inert help-string identifiers baked into libraries (never fetched):
// the SVG XML namespace and motion.dev troubleshooting links.
const remotePattern = /https?:\/\/(?!www\.w3\.org\/)(?!motion\.dev\/troubleshooting)(?!react\.dev\/errors)[^\s"'<]+/;
const indexHtml = readFileSync(join(process.cwd(), "dist", "index.html"), "utf8");
if (remotePattern.test(indexHtml)) {
  console.error("check-bundle: dist/index.html references a remote URL.");
  process.exit(1);
}
for (const name of files) {
  if (!name.endsWith(".js")) continue;
  const text = readFileSync(join(distAssets, name), "utf8");
  const match = text.match(remotePattern);
  if (match) {
    console.error("check-bundle: " + name + " references a remote URL: " + match[0]);
    process.exit(1);
  }
}

rows.sort((a, b) => b[1] - a[1]);
console.log("bundle (raw bytes):");
for (const [path, size] of rows) console.log("  " + size + "\t" + path);
console.log("  js total=" + jsTotal + " single-max=" + jsSingleMax + " css=" + cssTotal + " fonts=" + fontTotal + " other=" + otherTotal);

const failures = [];
if (jsTotal > BUDGETS.jsTotal) failures.push("js total " + jsTotal + " > budget " + BUDGETS.jsTotal);
if (jsSingleMax > BUDGETS.jsSingle) failures.push("largest js chunk " + jsSingleMax + " > budget " + BUDGETS.jsSingle);
if (cssTotal > BUDGETS.cssTotal) failures.push("css total " + cssTotal + " > budget " + BUDGETS.cssTotal);
if (fontTotal > BUDGETS.fontTotal) failures.push("font total " + fontTotal + " > budget " + BUDGETS.fontTotal);
if (otherTotal > BUDGETS.otherTotal) failures.push("other assets " + otherTotal + " > budget " + BUDGETS.otherTotal);

if (failures.length > 0) {
  console.error("check-bundle: BUDGET EXCEEDED");
  for (const failure of failures) console.error("  " + failure);
  process.exit(1);
}
console.log("check-bundle: within budget");
