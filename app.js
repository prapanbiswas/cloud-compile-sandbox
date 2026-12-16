// Default backup script template if local storage is clean
const defaultCodeTemplate = `#include <Arduino.h>\n\n#define LED_PIN 2\n\nvoid setup() {\n    pinMode(LED_PIN, OUTPUT);\n    Serial.begin(115200);\n}\n\nvoid loop() {\n    digitalWrite(LED_PIN, HIGH);\n    delay(1000);\n    digitalWrite(LED_PIN, LOW);\n    delay(1000);\n}`;

// Fixed / Added: Automatic Local Storage Backup Engine
let ready;
window.addEventListener('DOMContentLoaded', () => {
    const editor = document.getElementById('codeEditor');

    // Restore script workspace
    const savedCode = localStorage.getItem('cloud_ide_backup_code');
    editor.value = savedCode ? savedCode : defaultCodeTemplate;

    // Restore configuration fields
    if(localStorage.getItem('cloud_ide_user')) document.getElementById('ghUser').value = localStorage.getItem('cloud_ide_user');
    if(localStorage.getItem('cloud_ide_repo')) document.getElementById('ghRepo').value = localStorage.getItem('cloud_ide_repo');
    if(localStorage.getItem('cloud_ide_pat')) document.getElementById('ghPat').value = localStorage.getItem('cloud_ide_pat');

    // Hook instant backup listener
    editor.addEventListener('input', () => {
        localStorage.setItem('cloud_ide_backup_code', editor.value);
    });

    ready = initLibraryManager();

    // Keep track of settings adjustments dynamically
    document.getElementById('ghUser').addEventListener('input', (e) => localStorage.setItem('cloud_ide_user', e.target.value.trim()));
    document.getElementById('ghRepo').addEventListener('input', (e) => localStorage.setItem('cloud_ide_repo', e.target.value.trim()));
    document.getElementById('ghPat').addEventListener('input', (e) => localStorage.setItem('cloud_ide_pat', e.target.value.trim()));
});

// UI Navigation Bindings
function changeView(view) {
    if(view === 'editor') {
        document.body.classList.remove('show-execution');
        document.getElementById('displayViewTitle').textContent = "Editor";
    } else {
        document.body.classList.add('show-execution');
        document.getElementById('displayViewTitle').textContent = "Execution Deck";
    }
}

const term = {
    log: (msg, type = 'info') => {
        const logEl = document.getElementById('termLog');
        const span = document.createElement('span');
        span.className = `log-${type}`;
        span.textContent = `${msg}\n`;
        logEl.appendChild(span);
        logEl.scrollTop = logEl.scrollHeight;
    },
    clear: () => { document.getElementById('termLog').innerHTML = ''; }
};

document.getElementById('btnOpenDrawer').addEventListener('click', () => document.body.classList.add('drawer-open'));
document.getElementById('btnCloseDrawer').addEventListener('click', () => document.body.classList.remove('drawer-open'));
document.getElementById('drawerOverlay').addEventListener('click', () => document.body.classList.remove('drawer-open'));
document.getElementById('btnReturnEditor').addEventListener('click', () => changeView('editor'));

/* ---------- Library manager ---------- */
const $ = id => document.getElementById(id);
const store = {
    get(key, fallback) { try { const v = localStorage.getItem(key); return v === null ? fallback : v; } catch { return fallback; } },
    set(key, value) { try { localStorage.setItem(key, value); } catch { /* storage unavailable */ } },
    del(key) { try { localStorage.removeItem(key); } catch { /* storage unavailable */ } },
    json(key, fallback) { try { return JSON.parse(this.get(key, '')) || fallback; } catch { return fallback; } }
};

let curated = {};
const cache = new Map();                                   // "platform|header" -> lookup result
let detected = [];                                         // results for the current code
let manual = store.json('cloud_ide_manual_libs', []);      // lines added by the user
let choices = store.json('cloud_ide_lib_choices', {});     // header -> chosen line, "" = skip
let customIni = store.get('cloud_ide_custom_ini', null);   // non-null once edited by hand
let scanId = 0, scanPromise = Promise.resolve(), scanTimer;

const board = () => $('boardType').value;

function el(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined) node.textContent = text;      // registry text is never parsed as HTML
    return node;
}

function chosenLine(d) {
    if (Object.prototype.hasOwnProperty.call(choices, d.header)) return choices[d.header];
    // Ambiguous guesses are not added until the user picks one.
    if (!d.pick || d.confidence === 'check') return '';
    return Libs.depLine(d.pick);
}

const autoIni = () => Libs.generateIni(board(), [...detected.map(chosenLine), ...manual]);
const currentIni = () => customIni !== null ? customIni : autoIni();
const needsReview = d => !chosenLine(d) && !Object.prototype.hasOwnProperty.call(choices, d.header);

function refresh() {
    $('iniEditor').value = currentIni();
    $('btnResetIni').hidden = customIni === null;
    $('iniState').textContent = customIni === null
        ? 'Automatic: follows your code and library list. Edit below to take control.'
        : 'Edited by you: library and board changes will not touch this file until you reset.';
    const open = detected.filter(needsReview).length;
    $('libCount').textContent = open ? `${open} !` : detected.map(chosenLine).filter(Boolean).length + manual.length;
    $('libCount').classList.toggle('attention', open > 0);
}

const LABELS = {
    known: ['good', 'Shortlisted'], match: ['good', 'Name match'], only: ['good', 'Only result'],
    check: ['warn', 'Choose one'], none: ['bad', 'Not found'], error: ['bad', 'Lookup failed'], pending: ['warn', 'Searching…']
};

function renderDetected() {
    const list = $('detectedList');
    list.replaceChildren();
    for (const d of detected) {
        const card = el('div', 'card');
        const head = el('div', 'row');
        const [tone, label] = LABELS[d.confidence];
        head.append(el('span', 'mono', d.header), el('span', 'chip ' + tone, label));
        card.append(head);
        if (d.alternatives.length) {
            const select = el('select');
            select.setAttribute('aria-label', 'Library for ' + d.header);
            select.append(new Option(d.confidence === 'check' ? 'Pick a library…' : 'Do not add a library', ''));
            if (d.confidence === 'check') select.append(new Option('Do not add a library', 'skip'));
            for (const c of d.alternatives) select.append(new Option(`${c.id} ${c.version}`, Libs.depLine(c)));
            const line = chosenLine(d);
            if (line && ![...select.options].some(o => o.value === line)) select.append(new Option(line, line));
            select.value = choices[d.header] === '' && d.confidence === 'check' ? 'skip' : line;
            const about = el('div', 'hint');
            const describe = () => {
                const c = d.alternatives.find(x => Libs.depLine(x) === select.value);
                about.textContent = c ? c.description : '';
            };
            select.addEventListener('change', () => {
                if (select.value === '' && d.confidence === 'check') delete choices[d.header];
                else choices[d.header] = select.value === 'skip' ? '' : select.value;
                store.set('cloud_ide_lib_choices', JSON.stringify(choices));
                describe(); refresh();
            });
            describe();
            card.append(select, about);
        } else if (d.confidence !== 'pending') {
            card.append(el('div', 'hint', d.error
                ? `${d.error}. The build can still try to resolve it, or add it yourself below.`
                : 'No registry match. Search below, or ignore this if the header is part of the board SDK.'));
        }
        list.append(card);
    }
}

async function scan(force) {
    const id = ++scanId;
    const platform = Libs.BOARDS[board()].platform;
    const headers = Libs.findHeaders($('codeEditor').value, platform);
    const key = h => platform + '|' + h;
    if (force) headers.forEach(h => cache.delete(key(h)));
    const placeholder = h => cache.get(key(h)) || { header: h, pick: null, confidence: 'pending', alternatives: [] };
    detected = headers.map(placeholder);
    $('detectStatus').textContent = headers.length ? 'Searching the PlatformIO Registry…' : 'No external libraries needed.';
    renderDetected(); refresh();

    await Promise.all(headers.filter(h => !cache.has(key(h))).map(async h => {
        try {
            cache.set(key(h), await Libs.resolveHeader(h, platform, curated));
        } catch (e) {
            // Not cached, so the next scan retries. A shortlisted library still works offline.
            const known = curated[h] ? { id: curated[h], name: curated[h].split('/')[1], version: '', description: '' } : null;
            const result = { header: h, pick: known, confidence: known ? 'known' : 'error',
                             alternatives: known ? [known] : [], error: e.message };
            if (id === scanId) detected = detected.map(d => d.header === h ? result : d);
        }
    }));
    if (id !== scanId) return;                             // a newer scan replaced this one
    detected = detected.map(d => cache.get(key(d.header)) || d);
    if (headers.length) $('detectStatus').textContent = detected.some(d => d.error)
        ? 'Some lookups failed. Check your connection, then tap Scan again.'
        : `${headers.length} external header${headers.length > 1 ? 's' : ''} found.`;
    renderDetected(); refresh();
}

const startScan = force => (scanPromise = scan(force));

function addManual(line) {
    line = line.trim();
    if (!line || manual.includes(line)) return;
    manual.push(line);
    store.set('cloud_ide_manual_libs', JSON.stringify(manual));
    renderManual(); refresh();
    if (customIni !== null) $('searchStatus').textContent =
        'Saved to your list, but your hand-edited platformio.ini is unchanged. Reset it on that tab to include this.';
}

function renderManual() {
    const list = $('manualList');
    list.replaceChildren();
    if (!manual.length) list.append(el('div', 'hint', 'Nothing yet. Search above or paste a line.'));
    manual.forEach(line => {
        const row = el('div', 'card row');
        row.style.flexDirection = 'row';
        const remove = el('button', 'btn', 'Remove');
        remove.addEventListener('click', () => {
            manual = manual.filter(l => l !== line);
            store.set('cloud_ide_manual_libs', JSON.stringify(manual));
            renderManual(); refresh();
        });
        row.append(el('span', 'mono', line), remove);
        list.append(row);
    });
}

async function runSearch(event) {
    event.preventDefault();
    let query = $('searchInput').value.trim();
    if (!query) return;
    const github = $('searchSource').value === 'github';
    $('searchStatus').textContent = 'Searching…';
    $('searchResults').replaceChildren();
    try {
        if (!github) query = /\.(h|hpp)$/i.test(query) ? `type:library header:"${query}"` : `type:library ${query}`;
        const results = await (github ? Libs.githubSearch(query) : Libs.registrySearch(query));
        $('searchStatus').textContent = !results.length ? 'No results. Try a shorter name or the other source.'
            : github ? 'GitHub results are unvetted. Check that a repository really is the library you want.' : '';
        for (const r of results) {
            const card = el('div', 'card');
            const head = el('div', 'row');
            const add = el('button', 'btn', 'Add');
            add.addEventListener('click', () => {
                add.textContent = 'Added'; add.disabled = true;
                addManual(r.line || Libs.depLine(r));
            });
            head.append(el('span', 'mono', `${r.id} ${r.version}`), add);
            card.append(head, el('div', 'hint', `${r.tier} · ${r.description}`));
            $('searchResults').append(card);
        }
    } catch (e) {
        $('searchStatus').textContent = `Search failed: ${e.message}. You can still paste a library line below.`;
    }
}

async function initLibraryManager() {
    document.querySelectorAll('.tab').forEach(tab => tab.addEventListener('click', () => {
        document.querySelectorAll('.tab').forEach(t => t.setAttribute('aria-selected', String(t === tab)));
        document.querySelectorAll('.pane').forEach(p => p.classList.toggle('active', p.id === tab.dataset.pane));
    }));
    $('codeEditor').addEventListener('input', () => {
        clearTimeout(scanTimer);
        scanTimer = setTimeout(() => { scanTimer = null; startScan(); }, 900);
    });
    $('boardType').value = store.get('cloud_ide_board', 'esp32');
    $('boardType').addEventListener('change', () => { store.set('cloud_ide_board', board()); startScan(); });
    $('autoFix').checked = store.get('cloud_ide_autofix', 'true') === 'true';
    $('autoFix').addEventListener('change', () => store.set('cloud_ide_autofix', String($('autoFix').checked)));
    $('btnRescan').addEventListener('click', () => startScan(true));
    $('searchForm').addEventListener('submit', runSearch);
    $('manualForm').addEventListener('submit', e => {
        e.preventDefault(); addManual($('manualInput').value); $('manualInput').value = '';
    });
    $('iniEditor').addEventListener('input', () => {
        customIni = $('iniEditor').value;
        store.set('cloud_ide_custom_ini', customIni);
        const caret = [$('iniEditor').selectionStart, $('iniEditor').selectionEnd];
        refresh();
        $('iniEditor').setSelectionRange(...caret);
    });
    $('btnResetIni').addEventListener('click', () => {
        if (!confirm('Discard your platformio.ini edits and regenerate it?')) return;
        customIni = null; store.del('cloud_ide_custom_ini'); refresh();
    });
    renderManual();
    try { curated = await (await fetch('library-map.json')).json(); } catch { /* registry search still works */ }
    await startScan();
}

const toBase64 = text => {
    let binary = '';
    for (const byte of new TextEncoder().encode(text)) binary += String.fromCharCode(byte);
    return btoa(binary);
};
const fromBase64 = text => new TextDecoder().decode(Uint8Array.from(atob(text.replace(/\s/g, '')), c => c.charCodeAt(0)));

let lastBuildId = null;
async function runCompilationPipeline() {
    const user = document.getElementById('ghUser').value.trim();
    const repo = document.getElementById('ghRepo').value.trim();
    const pat = document.getElementById('ghPat').value.trim();
    const code = document.getElementById('codeEditor').value;

    if (!user || !repo || !pat) {
        alert("Credentials missing! Slide open the configuration panel and provide valid repository authorization options.");
        document.body.classList.add('drawer-open');
        return;
    }

    const compileBtn = document.getElementById('btnCompile');
    compileBtn.disabled = true;
    // Finish any pending lookups so the build uses an up-to-date file.
    compileBtn.textContent = 'Checking…';
    await ready;
    if (scanTimer) { clearTimeout(scanTimer); scanTimer = null; startScan(); }
    let pending;
    do { pending = scanPromise; await pending; } while (pending !== scanPromise);
    compileBtn.textContent = 'Compile';

    if (customIni === null && detected.some(needsReview) &&
        !confirm('Some headers have no chosen library. Compile anyway?\n\nCancel to review them.')) {
        compileBtn.disabled = false;
        document.querySelector('[data-pane="paneLibs"]').click();
        return;
    }

    const ini = currentIni();
    const requestId = Date.now().toString(36) + '-' + Math.random().toString(36).slice(2, 8);
    const inputs = {
        code_b64: toBase64(code), ini_b64: toBase64(ini),
        request_id: requestId, auto_fix: String(document.getElementById('autoFix').checked)
    };
    if (JSON.stringify(inputs).length > 65000) {
        compileBtn.disabled = false;
        alert('This sketch is too large to send through a GitHub workflow input (limit is about 65,000 characters after encoding).');
        return;
    }

    document.getElementById('btnDownloadBundle').disabled = true;
    changeView('execution');
    term.clear();

    document.getElementById('statusTxt').textContent = "Compiling...";
    document.getElementById('statusDot').style.backgroundColor = "var(--warning)";
    term.log("platformio.ini being sent:\n" + ini, 'info');
    term.log("Sending request to GitHub Actions...", 'info');

    const headers = {
        "Authorization": `Bearer ${pat}`,
        "Accept": "application/vnd.github.v3+json",
        "Content-Type": "application/json"
    };

    try {
        const dispatch = await fetch(`https://api.github.com/repos/${user}/${repo}/actions/workflows/compile.yml/dispatches`, {
            method: 'POST',
            headers: headers,
            body: JSON.stringify({ ref: "main", inputs })
        });

        if (!dispatch.ok) throw new Error(`Server execution dispatch rejected with code status: ${dispatch.status}`);

        term.log("Workflow triggered successfully. Synchronizing tracker steps...", 'info');
        await new Promise(r => setTimeout(r, 4000));

        let runId = null;
        for (let i = 0; i < 20; i++) {
            const res = await fetch(`https://api.github.com/repos/${user}/${repo}/actions/workflows/compile.yml/runs?event=workflow_dispatch&per_page=20`, { headers, cache: 'no-store' });
            if (!res.ok) throw new Error(`Could not list workflow runs: ${res.status}`);
            const data = await res.json();
            const run = (data.workflow_runs || []).find(r => (r.display_title || '').includes(requestId));
            if (run) { runId = run.id; break; }
            await new Promise(r => setTimeout(r, 3000));
        }

        if(!runId) throw new Error("Could not find the workflow run. Check that the updated compile.yml is on the main branch.");
        term.log(`Linked live continuous runner container tracker ID: #${runId}`, 'info');

        let compilationSuccess = false;
        while(true) {
            const statusCheck = await fetch(`https://api.github.com/repos/${user}/${repo}/actions/runs/${runId}`, { headers, cache: 'no-store' });
            if (!statusCheck.ok) throw new Error(`Could not read run status: ${statusCheck.status}`);
            const runData = await statusCheck.json();
            term.log(`Container Build Engine Status: [${runData.status.toUpperCase()}]`, 'info');
            if(runData.status === 'completed') {
                compilationSuccess = (runData.conclusion === 'success');
                break;
            }
            await new Promise(r => setTimeout(r, 5000));
        }

        // Only show files that belong to this run, never leftovers from an earlier one.
        const readOutput = async name => {
            const res = await fetch(`https://api.github.com/repos/${user}/${repo}/contents/${name}?ref=build-output&t=${requestId}`, { headers, cache: 'no-store' });
            return res.ok ? fromBase64((await res.json()).content) : null;
        };
        const fresh = ((await readOutput('request_id.txt')) || '').trim() === requestId;
        if (fresh) {
            const log = await readOutput('compilation.log');
            if (log) {
                term.log("\n--- Compiler log ---", 'info');
                term.log(log, 'info');
            }
            const finalIni = await readOutput('platformio.ini');
            if (finalIni && finalIni.trim() !== ini.trim()) {
                term.log("\nAuto-fix changed platformio.ini:\n" + finalIni, 'warn');
                if (compilationSuccess && confirm('Auto-fix added libraries and the build passed. Use this platformio.ini from now on?')) {
                    customIni = finalIni; store.set('cloud_ide_custom_ini', finalIni); refresh();
                }
            }
        } else {
            term.log(`No log was published for this run. See https://github.com/${user}/${repo}/actions/runs/${runId}`, 'warn');
        }

        if(!compilationSuccess) throw new Error("Compilation failed. See the log above.");

        term.log("\nSuccess! Tap Download Firmware.", 'success');
        document.getElementById('statusTxt').textContent = "Finished";
        document.getElementById('statusDot').style.backgroundColor = "var(--success)";
        if (fresh) lastBuildId = requestId.replace(/[^A-Za-z0-9-]/g, '');
        document.getElementById('btnDownloadBundle').disabled = !fresh;

    } catch(e) {
        term.log(`\nPipeline Halted: ${e.message}`, 'error');
        document.getElementById('statusTxt').textContent = "Build Failed";
        document.getElementById('statusDot').style.backgroundColor = "var(--error)";
    } finally {
        document.getElementById('btnCompile').disabled = false;
    }
}

async function downloadFirmware() {
    const user = document.getElementById('ghUser').value.trim();
    const repo = document.getElementById('ghRepo').value.trim();
    const pat = document.getElementById('ghPat').value.trim();
    const base = `https://api.github.com/repos/${user}/${repo}/contents`;
    const get = (url, accept) => fetch(url, { headers: { Authorization: `Bearer ${pat}`, Accept: accept }, cache: 'no-store' });
    try {
        if (!lastBuildId) throw new Error('Compile first.');
        const list = await get(`${base}?ref=build-output&t=${Date.now()}`, 'application/vnd.github+json');
        if (!list.ok) throw new Error(`Could not read the build-output branch (${list.status}).`);
        const file = (await list.json()).find(f => f.name.startsWith(`firmware-${lastBuildId}.`));
        if (!file) throw new Error('No firmware file was published for this build. Check the log above.');
        const res = await get(`${base}/${encodeURIComponent(file.name)}?ref=build-output`, 'application/vnd.github.raw+json');
        if (!res.ok) throw new Error(`Download failed (${res.status}).`);
        const link = document.createElement('a');
        link.href = URL.createObjectURL(await res.blob());
        link.download = file.name;                        // different for every build
        document.body.appendChild(link);
        link.click();
        link.remove();
        setTimeout(() => URL.revokeObjectURL(link.href), 60000);
        term.log(`Downloaded ${file.name}`, 'success');
    } catch (e) {
        term.log(`Download error: ${e.message}`, 'error');
    }
}

// The button used to fetch a ZIP; relabel it for the single firmware file.
(() => {
    const button = document.getElementById('btnDownloadBundle');
    const label = [...button.childNodes].reverse().find(n => n.nodeType === 3 && n.nodeValue.trim());
    if (label) label.nodeValue = ' Download Firmware';
})();

document.getElementById('btnCompile').addEventListener('click', runCompilationPipeline);
document.getElementById('btnDownloadBundle').addEventListener('click', downloadFirmware);
