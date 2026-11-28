// [Linux fix] Bridge for the patched directory picker (see pickpatch.js).
try {
  contextBridge.exposeInMainWorld("boothFs", {
    pickDir: () => ipcRenderer.invoke("b2bfs:pick-dir"),
    list: (root, rel) => ipcRenderer.invoke("b2bfs:list", root, rel),
    read: (root, rel) => ipcRenderer.invoke("b2bfs:read", root, rel),
  });
} catch {}
