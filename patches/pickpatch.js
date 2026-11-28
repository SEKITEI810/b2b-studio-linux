/* B2B Studio Linux fix: replace the broken Chromium directory picker.
   Chromium's showDirectoryPicker on this Electron/Linux build resolves every
   dialog dismissal as AbortError, so the site can never open a USB drive.
   This patch routes picking through Electron's native dialog (via the
   boothFs preload bridge) and hands the site a FileSystemDirectoryHandle
   facade backed by main-process file reads. */
(() => {
  if (window.__b2bPickerPatched) return;
  const api = window.boothFs;
  if (!api) return; // not the booth window (no preload bridge)
  window.__b2bPickerPatched = true;

  const joinRel = (rel, name) => (rel ? rel + '/' + name : name);
  const notFound = (what) => new DOMException('not found: ' + what, 'NotFoundError');

  function dirHandle(root, rel, name) {
    const h = {
      __b2bFacade: true,
      kind: 'directory',
      name: name,
      _root: root,
      _rel: rel,
      async getDirectoryHandle(n) {
        const entries = await api.list(root, rel);
        const e = entries.find((x) => x.name === n && x.kind === 'directory');
        if (!e) throw notFound(n);
        return dirHandle(root, joinRel(rel, n), n);
      },
      async getFileHandle(n) {
        const entries = await api.list(root, rel);
        const e = entries.find((x) => x.name === n && x.kind === 'file');
        if (!e) throw notFound(n);
        return fileHandle(root, joinRel(rel, n), n);
      },
      async removeEntry() {
        throw new DOMException('read-only', 'InvalidModificationError');
      },
      async resolve() { return null; },
      async isSameEntry(o) {
        return !!(o && o.__b2bFacade && o.kind === 'directory' && o._root === root && o._rel === rel);
      },
      async queryPermission() { return 'granted'; },
      async requestPermission() { return 'granted'; },
      async *values() {
        const entries = await api.list(root, rel);
        for (const e of entries) {
          yield e.kind === 'directory'
            ? dirHandle(root, joinRel(rel, e.name), e.name)
            : fileHandle(root, joinRel(rel, e.name), e.name);
        }
      },
      async *keys() {
        const entries = await api.list(root, rel);
        for (const e of entries) yield e.name;
      },
      async *entries() {
        const entries = await api.list(root, rel);
        for (const e of entries) {
          yield [e.name, e.kind === 'directory'
            ? dirHandle(root, joinRel(rel, e.name), e.name)
            : fileHandle(root, joinRel(rel, e.name), e.name)];
        }
      },
    };
    h[Symbol.asyncIterator] = h.values;
    return h;
  }

  function fileHandle(root, rel, name) {
    return {
      __b2bFacade: true,
      kind: 'file',
      name: name,
      _root: root,
      _rel: rel,
      async getFile() {
        const buf = await api.read(root, rel);
        return new File([buf], name);
      },
      async createWritable() {
        throw new DOMException('read-only', 'InvalidModificationError');
      },
      async isSameEntry(o) {
        return !!(o && o.__b2bFacade && o.kind === 'file' && o._root === root && o._rel === rel);
      },
      async queryPermission() { return 'granted'; },
      async requestPermission() { return 'granted'; },
    };
  }

  window.showDirectoryPicker = async function () {
    const r = await api.pickDir();
    if (!r) throw new DOMException('The user aborted a request.', 'AbortError');
    return dirHandle(r.rootId, '', r.name);
  };

  /* The site runs `t instanceof FileSystemDirectoryHandle || (t = structuredClone(t))`.
     Our facade is not a real handle, and structuredClone would throw on its
     methods — hand facades straight back instead. Everything else passes
     through to the native implementation untouched. */
  const origClone = window.structuredClone;
  if (typeof origClone === 'function') {
    window.structuredClone = function (v, o) {
      if (v && typeof v === 'object' && v.__b2bFacade) return v;
      return origClone(v, o);
    };
  }

  console.log('[b2bfs] directory picker patched (Linux fix)');
})();
