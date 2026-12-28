// Writes the licences of everything Another ships into src-tauri/resources/licenses.txt, which every installer includes.
import { spawnSync } from "node:child_process";
import { existsSync, readFileSync, readdirSync, writeFileSync } from "node:fs";
import path from "node:path";

const root = path.resolve(import.meta.dir, "..");
const read = (...parts: string[]) => readFileSync(path.join(root, ...parts), "utf8").replace(/\r\n/g, "\n").trim();
const REPO = "https://github.com/Zfinix/another";
const CHIAKI = "f30da0aaeb96fc0026cc03683153f682352e7d7c";
const X264 = "b35605ace3ddf7c1a5d67a2eb553f034aef41d55";

interface Part {
  name: string;
  license: string;
  url: string;
  authors?: string[];
  texts: string[];
}

const APP: Part[] = [
  { name: "Another", license: "MIT", url: REPO, texts: [read("LICENSE")] },
  { name: "scrcpy server 2.7, and parts of the Another phone server", license: "Apache-2.0", url: "https://github.com/Genymobile/scrcpy", texts: [read("server/NOTICE"), read("server/LICENSE")] },
  { name: "Kotlin standard library", license: "Apache-2.0", url: "https://github.com/JetBrains/kotlin", texts: [read("licenses/apache-2.0.txt")] },
  { name: "Android Debug Bridge (adb)", license: "Apache-2.0 and others, listed in NOTICE.txt beside this file", url: "https://developer.android.com/tools/releases/platform-tools", texts: [] },
  { name: "Fluent System Icons", license: "MIT", url: "https://github.com/microsoft/fluentui-system-icons", texts: [read("licenses/fluent-icons.txt")] },
];

const PS5: Part[] = [
  { name: "another-ps5, the PS5 helper", license: "AGPL-3.0-only with the OpenSSL exception", url: `${REPO}/tree/main/ps5`, texts: [read("licenses/agpl-3.0-openssl.txt")] },
  { name: "chiaki-ng, with the changes in ps5/chiaki.patch", license: "AGPL-3.0-only with the OpenSSL exception", url: `https://github.com/chiaki-ng/chiaki-ng/tree/${CHIAKI}`, texts: [read("licenses/agpl-3.0-openssl.txt")] },
  { name: "FFmpeg 9.1 (Windows and Linux)", license: "GPL-3.0-or-later", url: "https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz", texts: [read("licenses/gpl-3.0.txt")] },
  { name: "x264 (Windows and Linux)", license: "GPL-2.0-or-later", url: `https://code.videolan.org/videolan/x264/-/tree/${X264}`, texts: [read("licenses/gpl-2.0.txt")] },
  { name: "SDL 3.4.22 (Windows and Linux)", license: "Zlib", url: "https://github.com/libsdl-org/SDL", texts: [read("licenses/sdl.txt")] },
  { name: "nv-codec-headers (Windows and Linux)", license: "MIT", url: "https://github.com/FFmpeg/nv-codec-headers", texts: [read("licenses/nv-codec-headers.txt")] },
  { name: "AMD AMF headers (Windows)", license: "MIT", url: "https://github.com/GPUOpen-LibrariesAndSDKs/AMF", texts: [read("licenses/amf.txt")] },
  { name: "Implib.so (Linux)", license: "MIT", url: "https://github.com/yugr/Implib.so", texts: [read("licenses/implib.txt")] },
  { name: "OpenSSL", license: "Apache-2.0", url: "https://github.com/openssl/openssl", texts: [read("licenses/apache-2.0.txt")] },
  { name: "curl", license: "curl", url: "https://github.com/curl/curl", texts: [read("licenses/curl.txt")] },
  { name: "Opus", license: "BSD-3-Clause", url: "https://opus-codec.org", texts: [read("licenses/opus.txt")] },
  { name: "Jerasure", license: "BSD-3-Clause", url: "https://github.com/tsuraan/Jerasure", texts: [read("licenses/jerasure.txt")] },
  { name: "GF-Complete", license: "BSD-3-Clause", url: "https://github.com/ceph/gf-complete", texts: [read("licenses/gf-complete.txt")] },
  { name: "nanopb", license: "Zlib", url: "https://github.com/nanopb/nanopb", texts: [read("licenses/nanopb.txt")] },
  { name: "json-c", license: "MIT", url: "https://github.com/json-c/json-c", texts: [read("licenses/json-c.txt")] },
  { name: "MiniUPnPc", license: "BSD-3-Clause", url: "https://github.com/miniupnp/miniupnp", texts: [read("licenses/miniupnpc.txt")] },
  { name: "libevent", license: "BSD-3-Clause", url: "https://github.com/libevent/libevent", texts: [read("licenses/libevent.txt")] },
  { name: "zlib", license: "Zlib", url: "https://github.com/madler/zlib", texts: [read("licenses/zlib.txt")] },
];

const TARGETS = ["aarch64-apple-darwin", "x86_64-apple-darwin", "x86_64-unknown-linux-gnu", "x86_64-pc-windows-msvc"];

/** The standard text for packages that name a licence but leave its text out. */
const STANDARD: [RegExp, string][] = [
  [/\bMIT\b/, read("licenses/mit.txt")],
  [/Apache-2\.0/, read("licenses/apache-2.0.txt")],
  [/BSL-1\.0/, read("licenses/bsl-1.0.txt")],
  [/BSD-3-Clause/, read("licenses/bsd-3-clause.txt")],
  [/MPL-2\.0/, read("licenses/mpl-2.0.txt")],
];

/** Packages that only run while building, so none of their code ships. */
const BUILD_ONLY = new Set(["@tailwindcss/vite"]);

const repositoryUrl = (value: string) => value.replace(/^git\+/, "").replace(/^git:\/\//, "https://").replace(/\.git$/, "").replace(/^(?=[\w-]+\/[\w-]+$)/, "https://github.com/");

function licenseTexts(folder: string, license: string): string[] {
  const texts = readdirSync(folder, { withFileTypes: true })
    .filter((file) => file.isFile() && /^(licen[cs]e|copying|copyright|notice|unlicense)/i.test(file.name))
    .map((file) => readFileSync(path.join(folder, file.name), "utf8").replace(/\r\n/g, "\n").trim());
  if (texts.length) return texts;
  const standard = STANDARD.find(([name]) => name.test(license));
  if (!standard) throw new Error(`No licence text for ${folder} (${license})`);
  return [standard[1]];
}

function javascript(): Part[] {
  const found = new Map<string, Part>();
  const visit = (name: string, from: string) => {
    let folder = from;
    while (!existsSync(path.join(folder, "node_modules", name, "package.json"))) {
      if (folder === root) return;
      folder = path.dirname(folder);
    }
    folder = path.join(folder, "node_modules", name);
    const info = JSON.parse(readFileSync(path.join(folder, "package.json"), "utf8"));
    const key = `${name} ${info.version}`;
    if (found.has(key)) return;
    const source = typeof info.repository === "string" ? info.repository : info.repository?.url;
    found.set(key, { name: key, license: info.license, url: source ? repositoryUrl(source) : `https://www.npmjs.com/package/${name}`, texts: licenseTexts(folder, info.license) });
    for (const dependency of Object.keys(info.dependencies ?? {})) visit(dependency, folder);
  };
  for (const name of Object.keys(JSON.parse(read("package.json")).dependencies)) if (!BUILD_ONLY.has(name)) visit(name, root);
  return [...found.values()].sort((a, b) => a.name.localeCompare(b.name));
}

function cargo(args: string[]): string {
  const result = spawnSync("cargo", args, { cwd: root, encoding: "utf8", maxBuffer: 1 << 28 });
  if (result.status !== 0) throw new Error(result.stderr);
  return result.stdout;
}

function rust(): Part[] {
  const shipped = new Set(cargo(["tree", "--workspace", "--locked", "-e", "normal", ...TARGETS.flatMap((target) => ["--target", target]), "--prefix", "none", "-f", "{p}"])
    .split("\n").map((line) => line.split(" ").slice(0, 2).join(" ").replace(/ v/, " ")));
  const { packages } = JSON.parse(cargo(["metadata", "--format-version", "1", "--locked"]));
  return packages
    .filter((crate: { name: string; version: string; source: string | null }) => crate.source && shipped.has(`${crate.name} ${crate.version}`))
    .map((crate: { name: string; version: string; license: string | null; repository: string | null; manifest_path: string; authors: string[] }) => ({
      name: `${crate.name} ${crate.version}`,
      license: crate.license ?? "see the text below",
      url: crate.repository ?? `https://crates.io/crates/${crate.name}`,
      authors: crate.authors.map((author) => author.replace(/ ?<.*>/, "")).filter(Boolean),
      texts: licenseTexts(path.dirname(crate.manifest_path), crate.license ?? ""),
    }))
    .sort((a: Part, b: Part) => a.name.localeCompare(b.name));
}

const texts = new Map<string, { number: number; text: string }>();

function numberOf(text: string): number {
  const key = text.replace(/\s+/g, " ").toLowerCase();
  const known = texts.get(key) ?? { number: texts.size + 1, text };
  texts.set(key, known);
  return known.number;
}

function section(title: string, parts: Part[]): string {
  const blocks = parts.map(({ name, license, url, authors = [], texts }) => {
    const numbers = [...new Set(texts.map(numberOf))];
    return [
      name,
      license,
      ...(authors.length ? [`By ${authors.join(", ")}`] : []),
      url,
      ...(numbers.length ? [`${numbers.length === 1 ? "Text" : "Texts"} ${numbers.join(", ")}`] : []),
    ].join("\n  ");
  });
  return `${title}\n${"=".repeat(title.length)}\n\n${blocks.join("\n\n")}`;
}

const sections = [
  section("The app", APP),
  section("Playing a PS5", PS5),
  section("JavaScript packages and fonts", javascript()),
  section("Rust crates", rust()),
];
const full = [...texts.values()].map(({ number, text }) => `Text ${number}\n${"-".repeat(72)}\n\n${text}`);

const intro = `Another's licences

Another is free and open source under the MIT licence. The PS5 helper is a separate program under the AGPL-3.0.
The source for both, with the scripts that build them, is at ${REPO}

Another is not made by, connected with or approved by Sony or Google. Android is a trademark of Google LLC.
PlayStation, PS5 and DualSense are trademarks of Sony Interactive Entertainment Inc. Other names and logos belong to their owners.

Each part below has its licence and where its source is. The full texts are numbered at the end.`;

const out = path.join(root, "src-tauri", "resources", "licenses.txt");
writeFileSync(out, `${[intro, ...sections, "Full texts\n==========", ...full].join("\n\n\n")}\n`);
console.log(`${texts.size} texts, ${path.relative(root, out)}`);
