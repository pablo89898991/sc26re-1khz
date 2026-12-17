// The pages (overlay.html, remap.html) see window.sc26reApp only inside the Windows overlay app.
const { contextBridge, ipcRenderer } = require("electron");
contextBridge.exposeInMainWorld("sc26reApp", {
  /* the overlay's arrange mode: the see-through window takes the mouse only while it is on */
  edit: on => ipcRenderer.send("edit", !!on),
  /* the remapper's Arrange button: arranges the overlay over the screen */
  arrange: () => ipcRenderer.send("arrange"),
  /* the overlay page tells which firmware the connected controller runs (update check) */
  firmware: info => ipcRenderer.send("firmware", info),
  /* controller battery for the tray icon's tooltip (null: none reported) */
  battery: info => ipcRenderer.send("battery", info),
  /* 1.4: the 3D controller's window follows its area ({ x, y, size } in % of the screen, on) */
  modelRect: r => ipcRenderer.send("modelRect", r),
  /* 1.4: the menu window over the whole screen is shown only while a menu / toast / arranging is on it */
  menuShow: on => ipcRenderer.send("menuShow", !!on),
  /* 1.5: a Steam Input community layout by its number: { id, title, filename, vdf } */
  steamConfig: id => ipcRenderer.invoke("steamConfig", String(id)),
  /* 1.7: gyro mouse densify (the hidden companion_gyro page): the controller's running totals, and stop */
  gyroSample: (x, y, t) => ipcRenderer.send("gyroSample", x | 0, y | 0, t >>> 0),
  gyroStop: () => ipcRenderer.send("gyroStop"),
});
