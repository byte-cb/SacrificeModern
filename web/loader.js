/* Game assets are imported locally; only the engine is fetched from the host. */
var Module = window.Module || {};
(() => {
    'use strict';
    const $ = id => document.getElementById(id);
    const status = text => { $('status').textContent = text; };
    const megabytes = bytes => Math.round(bytes / 1e6).toLocaleString('en') + ' MB';
    // The start screen shows one step: choosing folders, the saved installation, or work in progress.
    const show = step => { for (const id of ['choose', 'saved', 'working']) $(id).hidden = id !== step; };
    const work = (task, total) => {
        show('working'); status('');
        $('task').textContent = task;
        if (total) { $('progress').max = total; progress(0); }
        else { $('progress').removeAttribute('value'); $('amount').textContent = ''; }
    };
    const progress = done => {
        $('progress').value = done;
        $('amount').textContent = megabytes(done) + ' of ' + megabytes($('progress').max);
    };
    // Lets the page draw before a long blocking step. A background tab draws no frames, hence the timer.
    const painted = () => new Promise(resolve => { requestAnimationFrame(() => setTimeout(resolve)); setTimeout(resolve, 150); });
    let ready;
    const runtimeReady = new Promise(resolve => { ready = resolve; });
    let busy = false, running = false, choosing = false, manifest = null;
    // The data and maps folders may be picked separately; each waits here until the other arrives.
    const staged = {data: null, maps: null};
    Module.canvas = $('canvas');
    Module.noInitialRun = true;
    Module.onRuntimeInitialized = () => { document.body.dataset.core = 'ready'; ready(); };
    Module.showError = text => {
        $('error-message').textContent = String(text);
        $('error').hidden = false;
        document.body.dataset.state = 'error';
    };
    Module.onAbort = reason => Module.showError(reason);
    Module.setStatus = () => {}; // The engine's own download messages; the start screen has its own.
    Module.appReady = () => {
        $('loader').hidden = true;
        document.title = 'Sacrifice'; // The engine names the page after its window.
        $('fullscreen').disabled = false;
        $('bar').hidden = false;
        requestAnimationFrame(() => $('bar').classList.add('shown'));
        setTimeout(() => $('bar').classList.remove('shown'), 8000);
        document.body.dataset.state = 'ready';
        Module.canvas.focus();
    };
    const request = operation => new Promise((resolve, reject) => {
        operation.onsuccess = () => resolve(operation.result);
        operation.onerror = () => reject(operation.error);
    });
    const finished = transaction => new Promise((resolve, reject) => {
        transaction.oncomplete = resolve;
        transaction.onabort = transaction.onerror = () => reject(transaction.error || new Error('Cache transaction failed'));
    });
    const database = new Promise((resolve, reject) => {
        const open = indexedDB.open('SacrificeModern-game-data', 1);
        open.onupgradeneeded = () => {
            open.result.createObjectStore('files');
            open.result.createObjectStore('meta');
        };
        open.onsuccess = () => { open.result.onversionchange = () => open.result.close(); resolve(open.result); };
        open.onerror = () => reject(open.error);
        open.onblocked = () => status('Close the other tabs running this game, then reload.');
    });
    const lock = work => navigator.locks ? navigator.locks.request('SacrificeModern-game-data', work) : work();
    const put = async (db, store, key, value) => {
        const transaction = db.transaction(store, 'readwrite'), done = finished(transaction);
        transaction.objectStore(store).put(value, key);
        await done;
    };
    const read = (db, store, key) => request(db.transaction(store).objectStore(store).get(key));
    const cleanFiles = (db, keep) => new Promise((resolve, reject) => {
        const transaction = db.transaction('files', 'readwrite'), store = transaction.objectStore('files');
        // A key cursor cannot delete (IDBCursor.delete throws InvalidStateError); delete through the store.
        const cursor = store.openKeyCursor();
        cursor.onsuccess = () => {
            const item = cursor.result;
            if (!item) return;
            if (!keep || !String(item.key).startsWith(keep + '|')) store.delete(item.primaryKey);
            item.continue();
        };
        transaction.oncomplete = resolve;
        transaction.onabort = transaction.onerror = () => reject(transaction.error);
    });
    const updateButtons = () => {
        const locked = busy || running;
        for (const id of ['folder', 'data-folder', 'maps-folder']) $(id).disabled = locked;
        for (const role of ['data', 'maps']) {
            $(role + '-pick').classList.toggle('done', !!staged[role]);
            $(role + '-pick').querySelector('.go').textContent = staged[role] ? 'Chosen' : 'Choose';
        }
        for (const id of ['start', 'forget', 'replace']) $(id).disabled = locked || !manifest;
        for (const button of document.querySelectorAll('[data-world]')) button.disabled = locked || !manifest;
        $('back').hidden = !manifest;
        $('forget').textContent = 'Remove from browser';
        if (manifest) $('stored').textContent = megabytes(manifest.bytes) + ' of game files kept in this browser'
            + (manifest.files.some(file => file.path.startsWith('remastered/')) ? ', with remastered art.' : '.');
        if (!locked) show(manifest && !choosing ? 'saved' : 'choose');
    };
    const errorText = error => error?.name === 'QuotaExceededError'
        ? 'The browser has insufficient storage for the game files. Free browser storage and try again.'
        : (error?.message || String(error));
    // The folders the game reads. `remastered` is optional replacement art and keeps its file names' case,
    // which the engine's lookups use; the original files are looked up in lower case.
    const roots = ['data', 'maps', 'remastered'];
    const normalize = relative => {
        const parts = relative.replaceAll('\\', '/').split('/');
        if (!roots.includes(parts[0]?.toLowerCase())) parts.shift();
        const root = parts[0]?.toLowerCase();
        if (!roots.includes(root) || parts.length < 2) return null;
        if (parts.some(part => !part || part === '.' || part === '..')) throw new Error('Invalid file path in the selected folder');
        return root === 'remastered' ? [root, ...parts.slice(1)].join('/') : parts.join('/').toLowerCase();
    };
    async function importFiles(selection) {
        if (busy || running) return;
        busy = true; updateButtons();
        try {
            const files = [], paths = new Set();
            for (const item of selection) {
                const path = normalize(item.path);
                if (!path) continue;
                if (paths.has(path)) throw new Error('Duplicate file path: ' + path);
                paths.add(path); files.push({path, blob: item.blob});
            }
            if (!paths.has('data/main.wad') || !files.some(file => file.path.startsWith('maps/') && file.path.endsWith('.scp')))
                throw new Error('That needs both the data folder (with main.wad in it) and the maps folder (with .scp maps).');
            if (navigator.storage?.persist) await navigator.storage.persist();
            const generation = crypto.randomUUID(), bytes = files.reduce((sum, file) => sum + file.blob.size, 0);
            work('Saving the game files', bytes);
            await lock(async () => {
                const db = await database;
                const active = await read(db, 'meta', 'active');
                // Clean abandoned imports first, while preserving the last complete installation.
                await cleanFiles(db, active?.generation);
                let copied = 0;
                try {
                    for (const file of files) {
                        await put(db, 'files', generation + '|' + file.path, file.blob);
                        progress(copied += file.blob.size);
                    }
                    const next = {generation, bytes, files: files.map(file => ({path: file.path, size: file.blob.size}))};
                    await put(db, 'meta', 'active', next);
                    manifest = next;
                } catch (error) { await cleanFiles(db, active?.generation); throw error; }
                await cleanFiles(db, generation);
            });
            choosing = false; status('');
        } catch (error) { status(errorText(error)); }
        finally { busy = false; updateButtons(); }
    }
    $('folder').addEventListener('change', event => {
        const selection = Array.from(event.target.files, blob => ({path: blob.webkitRelativePath, blob}));
        event.target.value = '';
        importFiles(selection);
    });
    // A picked folder keeps its own name as the first path part; it is renamed to the role it was picked for.
    const stage = (role, event) => {
        const files = Array.from(event.target.files, blob => {
            const parts = blob.webkitRelativePath.replaceAll('\\', '/').split('/');
            parts[0] = role;
            return {path: parts.join('/'), blob};
        });
        event.target.value = '';
        if (!files.length || busy || running) return;
        const valid = role === 'data'
            ? files.some(file => file.path.toLowerCase() === 'data/main.wad')
            : files.some(file => file.path.toLowerCase().endsWith('.scp'));
        if (!valid) {
            status(role === 'data' ? 'That folder has no main.wad. Choose the data folder inside the game folder.'
                                   : 'That folder has no .scp maps. Choose the maps folder inside the game folder.');
            return;
        }
        staged[role] = files;
        if (staged.data && staged.maps) {
            const selection = [...staged.data, ...staged.maps];
            staged.data = staged.maps = null;
            importFiles(selection);
        } else {
            status(role === 'data' ? 'Now choose the maps folder.' : 'Now choose the data folder.');
            updateButtons();
        }
    };
    $('data-folder').addEventListener('change', event => stage('data', event));
    $('maps-folder').addEventListener('change', event => stage('maps', event));
    async function walk(entry, prefix, result) {
        const path = prefix + entry.name;
        if (entry.isFile) result.push({path, blob: await new Promise((resolve, reject) => entry.file(resolve, reject))});
        else if (entry.isDirectory) {
            const reader = entry.createReader();
            for (;;) {
                const batch = await new Promise((resolve, reject) => reader.readEntries(resolve, reject));
                if (!batch.length) break;
                for (const child of batch) await walk(child, path + '/', result);
            }
        }
    }
    $('loader').addEventListener('dragover', event => { event.preventDefault(); $('drop').classList.add('drag'); });
    $('loader').addEventListener('dragleave', event => { if (!$('loader').contains(event.relatedTarget)) $('drop').classList.remove('drag'); });
    $('loader').addEventListener('drop', async event => {
        event.preventDefault(); $('drop').classList.remove('drag');
        if (busy || running) return;
        try {
            const entries = Array.from(event.dataTransfer.items, item => item.webkitGetAsEntry?.()).filter(Boolean);
            const selection = [];
            for (const entry of entries) await walk(entry, '', selection);
            await importFiles(selection);
        } catch (error) { status(errorText(error)); }
    });
    const sync = populate => new Promise((resolve, reject) => Module.FS.syncfs(populate, error => error ? reject(error) : resolve()));
    // Share the busy/again flags used by DocumentStore's write-triggered syncs.
    const flushPreferences = () => {
        const state = Module.saveSync || (Module.saveSync = {busy: false, again: false});
        state.again = true;
        if (state.busy) return;
        const flush = () => {
            state.busy = true; state.again = false;
            sync(false).catch(error => console.error('Preference sync failed', error)).finally(() => {
                state.busy = false;
                if (state.again) flush();
            });
        };
        flush();
    };
    const supported = window.isSecureContext && !!navigator.gpu;
    const unsupported = () => status(window.isSecureContext
        ? 'This browser has no WebGPU, which the game draws with. Use a current desktop version of Chrome or Edge.'
        : 'The game needs a secure address. Open this page over HTTPS or from localhost.');
    // `world` starts a skirmish on that god's map; the page address takes the same names (?debug-pyro).
    async function start(world) {
        if (busy || running) return;
        if (!supported) { unsupported(); return; }
        busy = true; updateButtons();
        try {
            work('Starting the engine');
            await runtimeReady;
            const FS = Module.FS;
            FS.mkdirTree('/game/data/local'); FS.mkdirTree('/game/maps'); FS.mkdirTree('/persist');
            FS.mount(Module.IDBFS, {}, '/persist');
            await sync(true);
            await lock(async () => {
                const db = await database;
                manifest = await read(db, 'meta', 'active');
                if (!manifest) throw new Error('The game files are no longer in this browser. Reload the page and choose them again.');
                work('Loading the game', manifest.bytes);
                let loaded = 0;
                for (const file of manifest.files) {
                    const blob = await read(db, 'files', manifest.generation + '|' + file.path);
                    if (!blob || blob.size !== file.size) throw new Error('Incomplete cache: ' + file.path + '. Reload the page and replace the game files.');
                    const destination = '/game/' + file.path;
                    FS.mkdirTree(destination.slice(0, destination.lastIndexOf('/')));
                    FS.writeFile(destination, new Uint8Array(await blob.arrayBuffer()), {canOwn: true});
                    progress(loaded += file.size);
                }
            });
            const args = ['--game-dir', '/game'], query = new URLSearchParams(location.search);
            if (world) args.push('--debug-' + world);
            else for (const name of ['trial', 'persephone', 'charnel', 'james', 'pyro', 'stratos', 'ethereal']) {
                if (query.has('debug-' + name)) args.push('--debug-' + name);
            }
            if (query.has('classic-look')) args.push('--classic-look');
            if (query.has('christmas')) args.push('--christmas');
            if (query.has('remastered-models')) args.push('--remastered-models');
            if (query.has('camera')) args.push('--camera', query.get('camera')); // X,Y,HEIGHT,YAW,PITCH, as on the desktop.
            if (query.has('file')) args.push('--file', query.get('file'));
            if (query.has('map')) args.push('--map', query.get('map'));
            running = true;
            $('canvas').hidden = false;
            document.body.dataset.state = 'starting';
            work('Waking the gods');
            await painted();
            Module.callMain(args);
        } catch (error) { Module.showError(errorText(error)); }
        finally { busy = false; updateButtons(); }
    }
    $('start').addEventListener('click', () => start());
    for (const button of document.querySelectorAll('[data-world]')) button.addEventListener('click', () => start(button.dataset.world));
    $('replace').addEventListener('click', () => { choosing = true; status(''); updateButtons(); });
    $('back').addEventListener('click', () => { choosing = false; staged.data = staged.maps = null; status(''); updateButtons(); });
    $('forget').addEventListener('click', async () => {
        if (busy || running || !manifest) return;
        const question = 'Really remove ' + megabytes(manifest.bytes) + '?'; // Asks once, on the button itself.
        if ($('forget').textContent !== question) { $('forget').textContent = question; return; }
        busy = true; updateButtons();
        try {
            await lock(async () => {
                const db = await database, transaction = db.transaction(['files', 'meta'], 'readwrite');
                const done = finished(transaction);
                transaction.objectStore('files').clear(); transaction.objectStore('meta').clear();
                await done;
            });
            manifest = null; status('Game files removed. Your characters, saves and settings are still here.');
        } catch (error) { status(errorText(error)); }
        finally { busy = false; updateButtons(); }
    });
    const fullscreen = () => {
        const change = document.fullscreenElement ? document.exitFullscreen() : $('viewport').requestFullscreen();
        change.catch(error => console.warn('Full screen refused', error)).finally(() => Module.canvas.focus());
    };
    $('fullscreen').addEventListener('click', fullscreen);
    $('fullscreen-help').addEventListener('click', fullscreen);
    $('controls').addEventListener('click', () => $('help').showModal());
    $('help').addEventListener('close', () => Module.canvas.focus());
    $('canvas').addEventListener('contextmenu', event => event.preventDefault());
    // Registered before the engine's own listeners, so keys pressed in the controls list stay out of the game.
    window.addEventListener('keydown', event => {
        if ($('help').open) { event.stopImmediatePropagation(); return; }
        if (running && event.key === 'F3' && $('loader').hidden) {
            event.preventDefault(); event.stopImmediatePropagation(); $('help').showModal(); return;
        }
        if (running && !['INPUT', 'TEXTAREA'].includes(event.target.tagName) &&
            ['F1', 'F2', 'F9', 'F10', 'Tab', ' ', 'ArrowUp', 'ArrowDown', 'ArrowLeft', 'ArrowRight'].includes(event.key)) event.preventDefault();
    }, true);
    document.addEventListener('visibilitychange', () => {
        if (running && document.hidden) flushPreferences();
    });
    database.then(async db => {
        manifest = await read(db, 'meta', 'active');
        updateButtons();
        if (!supported) unsupported();
    }).catch(error => Module.showError(errorText(error)));
})();
