/* Finds things in one of Sony's webpack bundles by name. Runs before the
 * bundle, and the scripts that use it follow in the same buffer. */
(function () {
  if (globalThis.__dngLoader) return;

  /* Calls visit with each loaded module's exports and their default export. */
  function eachExport(req, visit) {
    Object.keys(req.c).forEach((id) => {
      const exports = req.c[id] && req.c[id].exports;
      if (!exports || typeof exports !== 'object') return;
      visit(exports);
      if (exports.default && typeof exports.default === 'object') visit(exports.default);
    });
  }

  function findExport(req, test) {
    let found = null;
    eachExport(req, (e) => {
      if (!found && test(e)) found = e;
    });
    return found;
  }

  /* Retries hook until it returns true, since modules load over time. */
  function hookWhenLoaded(hook) {
    const timer = setInterval(() => {
      if (hook()) clearInterval(timer);
    }, 500);
  }

  /* webpack starts each module with factory.call(exports, module, exports,
   * require), so the first such call hands us the bundle's require. The shared
   * library's own loader runs before base_dll is set and is skipped. */
  function onRequire(use) {
    const call = Function.prototype.call;
    Function.prototype.call = function (self, ...args) {
      const req = args[2];
      if (args.length === 3 && globalThis.base_dll && typeof req === 'function' && req.c && req.m) {
        Function.prototype.call = call;
        use(req);
      }
      return Reflect.apply(this, self, args);
    };
  }

  globalThis.__dngLoader = {findExport, hookWhenLoaded, onRequire};
})();
