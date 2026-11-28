// [Linux fix] Native directory picking for the booth page.
// Chromium's FS-Access directory dialog always aborts on this build, so the
// page's showDirectoryPicker is replaced (see pickpatch.js) with a facade
// backed by these IPC handlers: pick a folder with Electron's own dialog,
// then serve directory listings and file bytes from the main process.
import { ipcMain as _bfsIpc, dialog as _bfsDialog, BrowserWindow as _bfsBW, app as _bfsApp } from "electron";
import _bfsFs from "node:fs";
import _bfsPath from "node:path";
import _bfsUrl from "node:url";
const _bfsRoots = new Map();
let _bfsSeq = 0;
function _bfsRegisterRoot(p) {
  const id = "r" + (++_bfsSeq) + Date.now().toString(36);
  _bfsRoots.set(id, p);
  return id;
}
function _bfsSafeJoin(root, rel) {
  const j = _bfsPath.resolve(root, "." + (rel ? "/" + rel : ""));
  if (j !== root && !j.startsWith(root + _bfsPath.sep)) throw new Error("path escapes root");
  return j;
}
_bfsIpc.handle("b2bfs:pick-dir", async (e) => {
  // Fallback: if usb-path.txt sits next to the app folder, use its path
  // directly without showing a dialog (one absolute path per line, first line).
  try {
    const txt = _bfsPath.join(_bfsPath.dirname(process.execPath), "..", "usb-path.txt");
    const first = _bfsFs.readFileSync(txt, "utf8").split(/\r?\n/)[0].trim();
    if (first && _bfsFs.statSync(first).isDirectory()) {
      return { rootId: _bfsRegisterRoot(first), name: _bfsPath.basename(first) };
    }
  } catch {}
  const stub = process.env.B2BFS_STUB_DIR;
  if (stub) return { rootId: _bfsRegisterRoot(stub), name: _bfsPath.basename(stub) };
  const win = _bfsBW.fromWebContents(e.sender);
  const r = await _bfsDialog.showOpenDialog(win, { properties: ["openDirectory"] });
  if (r.canceled || !r.filePaths.length) return null;
  const p = r.filePaths[0];
  return { rootId: _bfsRegisterRoot(p), name: _bfsPath.basename(p) };
});
_bfsIpc.handle("b2bfs:list", async (_e, rootId, rel) => {
  const root = _bfsRoots.get(rootId);
  if (!root) throw new Error("unknown root");
  const ents = await _bfsFs.promises.readdir(_bfsSafeJoin(root, rel || ""), { withFileTypes: true });
  return ents.map((en) => ({ name: en.name, kind: en.isDirectory() ? "directory" : "file" }));
});
_bfsIpc.handle("b2bfs:read", async (_e, rootId, rel) => {
  const root = _bfsRoots.get(rootId);
  if (!root) throw new Error("unknown root");
  return await _bfsFs.promises.readFile(_bfsSafeJoin(root, rel || ""));
});
let _bfsPatchSrc = "";
try {
  _bfsPatchSrc = _bfsFs.readFileSync(_bfsUrl.fileURLToPath(new URL("./pickpatch.js", import.meta.url)), "utf8");
} catch {}
_bfsApp.on("web-contents-created", (_e, wc) => {
  const inject = () => { if (_bfsPatchSrc) wc.executeJavaScript(_bfsPatchSrc).catch(() => {}); };
  wc.on("did-finish-load", inject);
  wc.on("did-navigate", () => setTimeout(inject, 300));
});
