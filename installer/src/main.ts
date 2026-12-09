// OptiScaler-F5 Setup UI. It only calls the commands of the Rust core; it decides nothing about files.
import { invoke } from "@tauri-apps/api/core";
import { open } from "@tauri-apps/plugin-dialog";
import "./style.css";

type Entry =
  | { kind: "add"; path: string; sha256: string; size: number; source: string }
  | { kind: "backup"; path: string; backup_path: string; crc32: string; sha256: string }
  | { kind: "ini_set"; path: string; section: string; key: string; value: string };
type Skipped = { path: string; reason: string };
type UiError = { code: string; message: string; manifest_path?: string | null };
type Plan = { warnings: string[]; game_dir: string; exe: string; proxy_name: string; release: string; entries: Entry[]; not_installed: Skipped[]; left_out: Skipped[] };
type Install = { exe_path: string; game_dir: string; manifest_path: string; release: string; proxy_name: string; installed_at: string; status?: string };
type FileCheck = { path: string; state: "unchanged" | "modified" | "missing" | "blocked" };
type Preview = { unfinished: boolean; game_running: boolean; foreign: string[]; manifest_path: string; release: string; files: FileCheck[]; backups: { path: string; backup_path: string; present: boolean }[]; needs_decision: string[] };
type Report = { deleted: string[]; restored: string[]; kept: string[]; already_gone: string[]; dirs_removed: string[]; notes: string[]; failed: string[] };

const view = document.getElementById("view")!;

function h(tag: string, attrs: Record<string, string> = {}, ...kids: (Node | string)[]): HTMLElement {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) e.setAttribute(k, v);
  for (const k of kids) e.append(k);
  return e;
}
function btn(text: string, cls: string, onclick: () => void): HTMLButtonElement {
  const b = h("button", { class: cls }, text) as HTMLButtonElement;
  b.onclick = onclick;
  return b;
}
function show(...nodes: Node[]) {
  view.replaceChildren(...nodes);
}
function asErr(e: unknown): UiError {
  if (e && typeof e === "object" && "code" in e && "message" in e) return e as UiError;
  return { code: "error", message: typeof e === "string" ? e : (e as Error)?.message ?? String(e) };
}
function msg(e: unknown): string {
  return asErr(e).message;
}

// Windows virtual-key codes the menu key can be set to, by name.
const KEY_NAMES: Record<number, string> = { 0x08: "Backspace", 0x09: "Tab", 0x13: "Pause", 0x14: "Caps Lock", 0x20: "Space", 0x21: "Page Up", 0x22: "Page Down", 0x23: "End", 0x24: "Home", 0x2d: "Insert", 0x2e: "Delete", 0x90: "Num Lock", 0x91: "Scroll Lock" };
function keyName(v: string): string {
  const t = v.trim();
  if (t === "" || t.toLowerCase() === "auto") return "Insert"; // the default menu key
  const n = Number(t);
  if (!Number.isFinite(n)) return `the key with code ${t}`;
  if (KEY_NAMES[n]) return KEY_NAMES[n];
  if (n >= 0x70 && n <= 0x87) return `F${n - 0x6f}`;
  if ((n >= 0x30 && n <= 0x39) || (n >= 0x41 && n <= 0x5a)) return String.fromCharCode(n);
  return `the key with code ${t}`;
}
function fileList(items: (string | Node)[]): HTMLElement {
  const ul = h("ul", { class: "files" });
  for (const i of items) ul.append(h("li", {}, i));
  return ul;
}
function section(title: string, hint: string, body: Node): HTMLElement {
  return h("div", { class: "card" }, h("h2", {}, title), h("p", { class: "hint" }, hint), body);
}

// ---------- screen 1: pick the release zip and the game ----------
let zipPath = "";
let exePath = "";
let proxy = "dxgi.dll";
let proxies: string[] = [];

async function pickFile(name: string, ext: string[]): Promise<string | null> {
  const r = await open({ multiple: false, directory: false, filters: [{ name, extensions: ext }] });
  return typeof r === "string" ? r : null;
}

async function screenStart(error = "") {
  if (!proxies.length) {
    const info = await invoke<{ names: string[]; default: string }>("proxy_names");
    proxies = info.names;
    proxy = info.default;
  }
  const zipBox = h("div", { class: zipPath ? "path" : "path empty" }, zipPath || "No file chosen");
  const exeBox = h("div", { class: exePath ? "path" : "path empty" }, exePath || "No game chosen");
  const next = btn("Show what will change", "primary", async () => {
    next.disabled = true;
    show(h("p", {}, "Opening the release and checking the game folder. This can take a few seconds."));
    try {
      const plan = await invoke<Plan>("prepare", { zipPath, exePath, proxy });
      screenPlan(plan);
    } catch (e) {
      const err = asErr(e);
      if (err.code === "already_installed" && err.manifest_path) {
        screenAlreadyInstalled(err.manifest_path);
      } else {
        await screenStart(err.message);
      }
    }
  }) as HTMLButtonElement;
  next.disabled = !zipPath || !exePath;
  const sel = h("select", { id: "proxy" }) as HTMLSelectElement;
  for (const p of proxies) {
    const o = h("option", { value: p }, p) as HTMLOptionElement;
    if (p === proxy) o.selected = true;
    sel.append(o);
  }
  sel.onchange = () => (proxy = sel.value);
  show(
    h("h2", {}, "Set up a game"),
    ...(error ? [h("div", { class: "error" }, error)] : []),
    h("label", {}, "1. The OptiScaler-F5 release (a .zip file you downloaded)"),
    h("div", { class: "row" }, zipBox, btn("Choose file...", "", async () => {
      const p = await pickFile("Release zip", ["zip"]);
      if (p) { zipPath = p; await screenStart(); }
    })),
    h("label", {}, "2. The game's .exe file"),
    h("div", { class: "row" }, exeBox, btn("Choose game...", "", async () => {
      const p = await pickFile("Game program", ["exe"]);
      if (p) { exePath = p; await screenStart(); }
    })),
    h("p", { class: "hint" }, "OptiScaler-F5 goes into the folder this exe is in."),
    h("label", { for: "proxy" }, "3. The file name OptiScaler-F5 will have in the game folder"),
    h("div", { class: "row" }, sel),
    h("p", { class: "hint" }, "The game loads OptiScaler-F5 under this name. dxgi.dll is right for most games."),
    h("div", { class: "actions" }, next),
  );
}

function screenAlreadyInstalled(manifestPath: string) {
  show(
    h("h2", {}, "OptiScaler-F5 is already set up here"),
    h("p", {}, "This game folder already has an OptiScaler-F5 install (or one that was left unfinished). Remove it first, then set up again."),
    h("div", { class: "actions" },
      btn("Back", "", () => void screenStart()),
      btn("Remove it...", "danger", () => void screenRemove({ exe_path: exePath, game_dir: "", manifest_path: manifestPath, release: "", proxy_name: "", installed_at: "" }))),
  );
}

// ---------- screen 2: the change list ----------
function screenPlan(plan: Plan) {
  const adds = plan.entries.filter((e) => e.kind === "add") as Extract<Entry, { kind: "add" }>[];
  const backups = plan.entries.filter((e) => e.kind === "backup") as Extract<Entry, { kind: "backup" }>[];
  const inis = plan.entries.filter((e) => e.kind === "ini_set") as Extract<Entry, { kind: "ini_set" }>[];
  const nodes: Node[] = [
    h("h2", {}, "Here is what will change"),
    h("p", {}, `Game folder: ${plan.game_dir}`),
    h("p", { class: "hint" }, `Nothing has been changed yet. Release: ${plan.release}.`),
    ...plan.warnings.map((w) => h("p", { class: "warn" }, w)),
    section(
      `OptiScaler-F5 will add ${adds.length} files`,
      "These are new files in the game folder (and the folders they need).",
      fileList(adds.map((a) => (a.source === "OptiScaler.dll" ? `${a.path}   (the OptiScaler-F5 program, from OptiScaler.dll)` : a.path))),
    ),
  ];
  if (backups.length)
    nodes.push(
      section(
        `${backups.length} existing files will be renamed to a backup`,
        "They are not deleted. Removing OptiScaler-F5 later puts them back under their old names.",
        fileList(backups.map((b) => h("span", {}, b.path, h("span", { class: "arrow" }, "  becomes  "), b.backup_path))),
      ),
    );
  nodes.push(
    section(
      inis.length ? `${inis.length} settings will be set in OptiScaler.ini` : "No settings are changed",
      inis.length ? "Only these lines change; the rest of the file stays as it is." : "OptiScaler-F5 starts with its normal default settings.",
      fileList(inis.map((i) => `[${i.section}] ${i.key} = ${i.value}`)),
    ),
  );
  if (plan.left_out.length)
    nodes.push(
      section(
        `${plan.left_out.length} files left out`,
        "These would go below a junction or link in the game folder. Files are never written through a link.",
        fileList(plan.left_out.map((s) => `${s.path}: ${s.reason}`)),
      ),
    );
  if (plan.not_installed.length)
    nodes.push(
      h("details", {}, h("summary", {}, `${plan.not_installed.length} files in the zip are not installed (documentation, old setup scripts)`),
        fileList(plan.not_installed.map((s) => `${s.path}: ${s.reason}`))),
    );
  const go = btn("Set up this game", "primary", async () => {
    go.disabled = true;
    show(h("h2", {}, "Setting up..."), h("p", {}, "Copying files. Please wait."));
    try {
      const m = await invoke<{ entries: unknown[]; game_dir: string }>("apply_prepared");
      const sk = inis.find((i) => i.key.toLowerCase() === "shortcutkey");
      screenDone(`Done. ${m.entries.length} steps were made in ${m.game_dir}.`, [
        `Start the game and press ${keyName(sk ? sk.value : "auto")} to open the OptiScaler-F5 menu.`,
        "To undo everything later, use Installed games and press Remove.",
      ]);
    } catch (e) {
      const err = asErr(e);
      // "Nothing was left changed" only when the core confirms the rollback finished.
      const text = err.code === "rolled_back" ? `Nothing was left changed. ${err.message}` : err.message;
      screenDone("", [], text);
    }
  }) as HTMLButtonElement;
  nodes.push(h("div", { class: "actions" }, btn("Back", "", async () => { await invoke("cancel_prepared"); await screenStart(); }), go));
  show(...nodes);
}

// ---------- screen 3: result ----------
function screenDone(ok: string, tips: string[], err = "") {
  show(
    h("h2", {}, err ? "It did not work" : "All set"),
    err ? h("div", { class: "error" }, err) : h("p", {}, ok),
    ...tips.map((t) => h("p", { class: "hint" }, t)),
    h("div", { class: "actions" }, btn("Open log", "", () => void invoke("open_log")), btn("Set up another game", "primary", () => { zipPath = ""; exePath = ""; void screenStart(); })),
  );
}

// ---------- screen 4: installed games ----------
async function screenInstalled() {
  let list: Install[] = [];
  let error = "";
  try { list = await invoke<Install[]>("list_installs"); } catch (e) { error = msg(e); }
  const rows = list.map((i) =>
    h("tr", {},
      h("td", { class: "mono" }, i.exe_path),
      h("td", {}, i.status === "applying" ? `${i.release}: unfinished setup (Remove puts the folder back)` : `${i.release} as ${i.proxy_name}`),
      h("td", {}, btn("Remove", "danger", () => void screenRemove(i))),
    ),
  );
  show(
    h("h2", {}, "Installed games"),
    ...(error ? [h("div", { class: "error" }, error)] : []),
    list.length
      ? h("table", {}, h("tr", {}, h("th", {}, "Game"), h("th", {}, "Release"), h("th", {})), ...rows)
      : h("p", {}, "No game has been set up with this app yet."),
  );
}

async function screenRemove(i: Install) {
  let prev: Preview;
  try { prev = await invoke<Preview>("remove_check", { manifestPath: i.manifest_path }); }
  catch (e) { show(h("h2", {}, "Remove"), h("div", { class: "error" }, msg(e)), btn("Back", "", () => void screenInstalled())); return; }
  const decisions: Record<string, "keep" | "delete"> = {};
  const changed = prev.files.filter((f) => f.state === "modified" && f.path !== "OptiScaler.ini");
  const nodes: Node[] = [
    h("h2", {}, "Remove OptiScaler-F5"),
    h("p", {}, i.exe_path),
    h("p", { class: "hint" }, `OptiScaler-F5 will delete the ${prev.files.filter((f) => f.state === "unchanged").length} files it added and put ${prev.backups.filter((b) => b.present).length} renamed files back. Nothing else is touched.`),
  ];
  if (prev.game_running) nodes.push(h("div", { class: "error" }, "The game is running. Close it first; Remove will not work while it runs."));
  if (prev.unfinished) nodes.push(h("p", { class: "warn" }, "This setup was never finished. Remove puts the folder back as it was."));
  const iniChanged = prev.files.some((f) => f.path === "OptiScaler.ini" && f.state === "modified");
  if (iniChanged) nodes.push(h("p", { class: "hint" }, "Your OptiScaler.ini has your own settings. It is saved as OptiScaler.ini.f5kept, and the ini you had before comes back (if you had one)."));
  if (prev.foreign.length)
    nodes.push(h("div", {}, h("p", { class: "hint" }, `Remove only deletes what OptiScaler-F5 put there. ${prev.foreign.length} other files in its folders (logs, settings the game saved) will stay, and so will the folders that hold them:`), fileList(prev.foreign.slice(0, 20))));
  const missingBackups = prev.backups.filter((b) => !b.present);
  if (missingBackups.length)
    nodes.push(h("div", { class: "error" }, "These backups are gone, so these files cannot be put back: " + missingBackups.map((b) => b.backup_path).join(", ")));
  const blocked = prev.files.filter((f) => f.state === "blocked");
  if (blocked.length) nodes.push(h("p", { class: "warn" }, "Left alone because they are behind a junction or link: " + blocked.map((f) => f.path).join(", ")));
  if (changed.length) {
    nodes.push(h("h2", { class: "warn" }, "These files were changed after OptiScaler-F5 put them there"));
    nodes.push(h("p", { class: "hint" }, "Choose for each one. Keep saves your version (as <name>.f5kept if an older file has to come back); Delete anyway removes it."));
    for (const f of changed) {
      decisions[f.path] = "keep";
      const sel = h("select", {}, h("option", { value: "keep" }, "Keep this file"), h("option", { value: "delete" }, "Delete anyway")) as HTMLSelectElement;
      sel.onchange = () => (decisions[f.path] = sel.value as "keep" | "delete");
      nodes.push(h("div", { class: "row" }, h("div", { class: "path" }, f.path), sel));
    }
  }
  const go = btn("Remove", "danger", async () => {
    go.disabled = true;
    try {
      const r = await invoke<Report>("remove_install", { manifestPath: i.manifest_path, decisions });
      show(
        h("h2", {}, r.failed.length ? "Removed, with problems" : "Removed"),
        h("p", {}, `${r.deleted.length} files deleted, ${r.restored.length} put back, ${r.kept.length} kept.`),
        ...r.notes.map((n) => h("p", { class: "hint" }, n)),
        h("div", { class: "actions" }, btn("Open log", "", () => void invoke("open_log")), btn("Installed games", "primary", () => void screenInstalled())),
      );
    } catch (e) {
      show(h("h2", {}, "Remove"), h("div", { class: "error" }, msg(e)), btn("Back", "", () => void screenInstalled()));
    }
  }) as HTMLButtonElement;
  go.disabled = prev.game_running;
  nodes.push(h("div", { class: "actions" }, btn("Cancel", "", () => void screenInstalled()), go));
  show(...nodes);
}

document.getElementById("nav-setup")!.onclick = () => void screenStart();
document.getElementById("nav-installed")!.onclick = () => void screenInstalled();
document.getElementById("nav-log")!.onclick = () => void invoke("open_log");
void screenStart();
