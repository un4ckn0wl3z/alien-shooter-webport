// Mount an IndexedDB-backed /save directory before main() so saves, settings and high scores persist.
Module.preRun = Module.preRun || [];
Module.preRun.push(function () {
  FS.mkdir('/save');
  FS.mount(IDBFS, {}, '/save');
  addRunDependency('idbfs-load');
  FS.syncfs(true, function (err) {
    if (err) console.warn('could not load saves', err);
    removeRunDependency('idbfs-load');
  });
});
