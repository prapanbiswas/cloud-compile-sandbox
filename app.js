// Cloud Compile Sandbox: web app logic. Library detection lives in libs.js.
'use strict';

// Where the code goes. The branch must already exist; this app never creates branches.
const BUILD_BRANCH = 'build';
const JOB_DIR = 'job';
const FILE_INI = `${JOB_DIR}/platformio.ini`;
const FILE_CODE = `${JOB_DIR}/src/main.cpp`;
const WORKFLOW_FILE = 'compile.yml';
const WORKFLOW_REF = 'main';

const CODE_KEY = 'cloud_ide_backup_code';
const INI_KEY = 'cloud_ide_custom_ini';

const defaultCodeTemplate = `#include <Arduino.h>\n\n#define LED_PIN 2\n\nvoid setup() {\n    pinMode(LED_PIN, OUTPUT);\n    Serial.begin(115200);\n}\n\nvoid loop() {\n    digitalWrite(LED_PIN, HIGH);\n    delay(1000);\n    digitalWrite(LED_PIN, LOW);\n    delay(1000);\n}`;

const $ = id => document.getElementById(id);
const sleep = ms => new Promise(r => setTimeout(r, ms));
const store = {
    get(key, fallback) { try { const v = localStorage.getItem(key); return v === null ? fallback : v; } catch { return fallback; } },
    set(key, value) { try { localStorage.setItem(key, value); } catch { /* storage unavailable */ } },
    del(key) { try { localStorage.removeItem(key); } catch { /* storage unavailable */ } },
    json(key, fallback) { try { return JSON.parse(this.get(key, '')) || fallback; } catch { return fallback; } }
};

/* ---------- Line numbers and counters ---------- */
// The gutter is a separate element that is moved with the textarea's scroll position.
// Text is never wrapped, so one number always lines up with one line.
function attachEditor(textarea, gutter, statsEl) {
    const inner = document.createElement('div');
    inner.className = 'gutter-inner';
    gutter.append(inner);
    let lines = 0, digits = 0, frame = 0;
    const follow = () => { frame = 0; inner.style.transform = `translateY(${-textarea.scrollTop}px)`; };
    textarea.addEventListener('scroll', () => { if (!frame) frame = requestAnimationFrame(follow); }, { passive: true });
    function update() {
        const text = textarea.value;
        let n = 1;
        for (let i = text.indexOf('\n'); i !== -1; i = text.indexOf('\n', i + 1)) n++;
        if (n !== lines) {                                  // typing a letter changes nothing here
            if (lines > 0 && n > lines && n - lines <= 200) {
                // A few new lines: add only the new numbers instead of rebuilding all of them.
                let extra = '';
                for (let i = lines + 1; i <= n; i++) extra += '\n' + i;
                inner.firstChild.appendData(extra);
            } else {
                const numbers = new Array(n);
                for (let i = 0; i < n; i++) numbers[i] = i + 1;
                inner.textContent = numbers.join('\n');
            }
            lines = n;
            if (String(n).length !== digits) {
                digits = String(n).length;
                gutter.style.width = `calc(${Math.max(digits, 2)}ch + 15px)`;
            }
        }
        statsEl.textContent = `${n.toLocaleString()} line${n === 1 ? '' : 's'} · ${text.length.toLocaleString()} characters`;
        follow();
    }
    return { update };
}
const codeView = attachEditor($('codeEditor'), $('codeGutter'), $('codeStats'));
const iniView = attachEditor($('iniEditor'), $('iniGutter'), $('iniStats'));

/* ---------- Draft saving ---------- */
// Saved shortly after you stop typing, so very long files stay smooth.
let saveTimer = null;
function saveNow() {
    clearTimeout(saveTimer); saveTimer = null;
    const code = $('codeEditor').value;
    if (code === '') store.del(CODE_KEY); else store.set(CODE_KEY, code);
    if (customIni === null || customIni === '') store.del(INI_KEY); else store.set(INI_KEY, customIni);
}
function saveSoon() { clearTimeout(saveTimer); saveTimer = setTimeout(saveNow, 300); }
window.addEventListener('pagehide', () => { if (saveTimer) saveNow(); });
document.addEventListener('visibilitychange', () => { if (document.hidden && saveTimer) saveNow(); });

// Restore the draft
{
    const saved = store.get(CODE_KEY, null);
    $('codeEditor').value = saved ? saved : defaultCodeTemplate;
    codeView.update();
    for (const [key, id] of [['cloud_ide_user', 'ghUser'], ['cloud_ide_repo', 'ghRepo'], ['cloud_ide_pat', 'ghPat']]) {
        const v = store.get(key, ''); if (v) $(id).value = v;
        $(id).addEventListener('input', e => store.set(key, e.target.value.trim()));
    }
}

/* ---------- Navigation and log ---------- */
function changeView(view) {
    document.body.classList.toggle('show-execution', view !== 'editor');
    $('displayViewTitle').textContent = view === 'editor' ? 'Editor' : 'Execution Deck';
}

const term = {
    log(msg, type = 'info') {
        const logEl = $('termLog');
        const stamp = document.createElement('span');
        stamp.className = 'log-time';
        stamp.textContent = new Date().toLocaleTimeString([], { hour12: false }) + '  ';
        const span = document.createElement('span');
        span.className = `log-${type}`;
        span.textContent = `${msg}\n`;
        logEl.append(stamp, span);
        logEl.scrollTop = logEl.scrollHeight;
    },
    clear() { $('termLog').replaceChildren(); }
};

$('btnOpenDrawer').addEventListener('click', () => document.body.classList.add('drawer-open'));
$('btnCloseDrawer').addEventListener('click', () => document.body.classList.remove('drawer-open'));
$('drawerOverlay').addEventListener('click', () => document.body.classList.remove('drawer-open'));
$('btnReturnEditor').addEventListener('click', () => changeView('editor'));

/* ---------- Library manager ---------- */
let curated = {};
const cache = new Map();                                   // "platform|header" -> lookup result
let detected = [];                                         // results for the current code
let manual = store.json('cloud_ide_manual_libs', []);      // lines added by the user
let choices = store.json('cloud_ide_lib_choices', {});     // header -> chosen line, "" = skip
let customIni = store.get(INI_KEY, null);   // non-null once edited by hand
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
    const text = currentIni();
    if ($('iniEditor').value !== text) $('iniEditor').value = text;
    iniView.update();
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
        codeView.update();
        saveSoon();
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
        customIni = $('iniEditor').value;     // an empty string is allowed while you retype it
        saveSoon();
        refresh();
    });
    $('btnResetIni').addEventListener('click', () => {
        if (!confirm('Discard your platformio.ini edits and regenerate it?')) return;
        customIni = null; store.del(INI_KEY); refresh();
    });
    renderManual();
    try { curated = await (await fetch('library-map.json')).json(); } catch { /* registry search still works */ }
    await startScan();
}


/* ---------- Clear ---------- */
$('btnClear').addEventListener('click', () => {
    if (!confirm('Clear the code, your platformio.ini edits and your added libraries, here and in the saved draft in this browser?\n\n' +
                 'Your token, repository details and the files already on the "build" branch are not touched.')) return;
    clearTimeout(scanTimer); scanTimer = null;
    $('codeEditor').value = '';
    codeView.update();
    customIni = null; manual = []; choices = {};
    store.del(CODE_KEY); store.del(INI_KEY); store.del('cloud_ide_manual_libs'); store.del('cloud_ide_lib_choices');
    renderManual();
    startScan();
});

/* ---------- Compile button states ---------- */
const BUTTON_TEXT = { idle: 'Compile', committing: 'Committing…', triggering: 'Triggering…',
                      compiling: 'Compiling…', done: 'Done ✓', failed: 'Failed' };
let idleTimer = null;
function setState(state) {
    const button = $('btnCompile');
    button.dataset.state = state;
    button.textContent = BUTTON_TEXT[state];
    button.disabled = ['committing', 'triggering', 'compiling'].includes(state);
    clearTimeout(idleTimer);
    if (state === 'done' || state === 'failed') idleTimer = setTimeout(() => setState('idle'), 6000);
}
function setStatus(text, color) {
    $('statusTxt').textContent = text;
    $('statusDot').style.backgroundColor = `var(--${color})`;
}

/* ---------- GitHub API ---------- */
const toBase64 = text => {
    const bytes = new TextEncoder().encode(text);
    let binary = '';
    for (let i = 0; i < bytes.length; i += 0x8000) binary += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
    return btoa(binary);
};
const fromBase64 = text => new TextDecoder().decode(Uint8Array.from(atob(text.replace(/\s/g, '')), c => c.charCodeAt(0)));

// The id GitHub gives a file: sha1 of "blob <size>\0<bytes>". Lets us compare without downloading.
async function blobSha(text) {
    const body = new TextEncoder().encode(text);
    const head = new TextEncoder().encode(`blob ${body.length}\0`);
    const all = new Uint8Array(head.length + body.length);
    all.set(head); all.set(body, head.length);
    const digest = await crypto.subtle.digest('SHA-1', all);
    return [...new Uint8Array(digest)].map(b => b.toString(16).padStart(2, '0')).join('');
}

async function apiError(res, action) {
    let msg = '';
    try { msg = (await res.json()).message || ''; } catch { /* no JSON body */ }
    const detail = msg ? ` GitHub said: "${msg}"` : '';
    if (res.status === 401) return `${action}: GitHub rejected the token (401). It may be wrong or expired.${detail}`;
    if (res.status === 403 || res.status === 429) {
        if (res.headers.get('x-ratelimit-remaining') === '0' || /rate limit/i.test(msg)) {
            const reset = Number(res.headers.get('x-ratelimit-reset'));
            const when = reset ? new Date(reset * 1000).toLocaleTimeString() : 'a few minutes';
            return `${action}: GitHub rate limit reached. Try again after ${when}.${detail}`;
        }
        if (/not accessible|permission/i.test(msg)) {
            return `${action}: the token cannot write files. In the token settings, set Contents to "Read and write" for this repository.${detail}`;
        }
        return `${action}: forbidden (403).${detail}`;
    }
    if (res.status === 404) return `${action}: not found (404). Check the username and repository name, that the "${BUILD_BRANCH}" branch exists, and that the token can access this repository.${detail}`;
    if (res.status === 422) return `${action}: GitHub refused the request (422).${detail}`;
    return `${action}: GitHub error ${res.status}.${detail}`;
}

function makeApi(user, repo, pat) {
    const base = `https://api.github.com/repos/${encodeURIComponent(user)}/${encodeURIComponent(repo)}`;
    async function call(path, init = {}, waited = false) {
        const res = await fetch(base + path, {
            cache: 'no-store', ...init,
            headers: { Authorization: `Bearer ${pat}`, Accept: 'application/vnd.github+json', ...(init.headers || {}) }
        });
        const wait = Number(res.headers.get('retry-after'));
        if ((res.status === 403 || res.status === 429) && !waited && wait > 0 && wait <= 60) {
            term.log(`GitHub asked us to slow down. Waiting ${wait}s…`, 'warn');
            await sleep(wait * 1000);
            return call(path, init, true);
        }
        return res;
    }

    // null when the file does not exist yet
    async function getFile(path) {
        const res = await call(`/contents/${path}?ref=${encodeURIComponent(BUILD_BRANCH)}&t=${Date.now()}`);
        if (res.status === 404) return null;
        if (!res.ok) throw new Error(await apiError(res, `Reading ${path}`));
        const data = await res.json();
        return { sha: data.sha, content: data.encoding === 'base64' ? data.content : null };
    }

    async function checkBranch() {
        const res = await call(`/branches/${encodeURIComponent(BUILD_BRANCH)}`);
        if (res.status === 404) {
            let msg = ''; try { msg = (await res.json()).message || ''; } catch { /* ignore */ }
            if (/branch/i.test(msg)) throw new Error(`The "${BUILD_BRANCH}" branch does not exist. Create it once on GitHub (see the setup steps). This app never creates branches.`);
        }
        if (!res.ok) throw new Error(await apiError(res, `Checking the "${BUILD_BRANCH}" branch`));
    }

    // Create or update one file. Returns 'created', 'updated' or 'unchanged'.
    async function putFile(path, text, buildId) {
        let local = null;
        try { local = await blobSha(text); } catch { /* not a secure page: compare contents instead */ }
        for (let attempt = 0; attempt < 2; attempt++) {
            const remote = await getFile(path);
            if (remote) {
                const same = local ? remote.sha === local : remote.content !== null && fromBase64(remote.content) === text;
                if (same) return 'unchanged';
            }
            const body = { message: `Build ${buildId}: ${path}`, content: toBase64(text), branch: BUILD_BRANCH };
            if (remote) body.sha = remote.sha;
            const res = await call(`/contents/${path}`, { method: 'PUT', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
            if (res.ok) return remote ? 'updated' : 'created';
            if ((res.status === 409 || res.status === 422) && attempt === 0) { await sleep(800); continue; }   // stale sha: fetch it again
            throw new Error(await apiError(res, `Writing ${path}`));
        }
    }

    // Wait until the new content can be read back from the branch.
    async function waitVisible(path, text) {
        let local = null;
        try { local = await blobSha(text); } catch { /* compare contents */ }
        for (let i = 0; i < 10; i++) {
            const remote = await getFile(path);
            if (remote && (local ? remote.sha === local : remote.content !== null && fromBase64(remote.content) === text)) return true;
            await sleep(1000);
        }
        return false;
    }

    return { call, getFile, putFile, waitVisible, checkBranch };
}

/* ---------- Compile ---------- */
// Sets customIni's flag for the auto-fix switch in the settings panel.
function withAutoFix(ini) {
    if ($('autoFix').checked || /^\s*custom_auto_fix\s*=/m.test(ini)) return ini;
    const lines = ini.split('\n');
    const at = lines.findIndex(l => /^\s*\[env:/.test(l));
    lines.splice(at === -1 ? lines.length : at + 1, 0, 'custom_auto_fix = false');
    return lines.join('\n');
}

let lastBuildId = null, running = false;
async function runCompilationPipeline() {
    if (running) return;
    const user = $('ghUser').value.trim(), repo = $('ghRepo').value.trim(), pat = $('ghPat').value.trim();
    if (!user || !repo || !pat) {
        alert('Credentials missing! Open the menu and enter your GitHub username, repository and token.');
        document.body.classList.add('drawer-open');
        return;
    }
    const code = $('codeEditor').value;
    if (!code.trim()) { alert('The code editor is empty.'); return; }

    running = true;
    setState('committing');
    try {
        // Finish any pending lookups so the build uses an up-to-date file.
        await ready;
        if (scanTimer) { clearTimeout(scanTimer); scanTimer = null; startScan(); }
        let pending;
        do { pending = scanPromise; await pending; } while (pending !== scanPromise);

        if (customIni === null && detected.some(needsReview) &&
            !confirm('Some headers have no chosen library. Compile anyway?\n\nCancel to review them.')) {
            setState('idle');
            document.querySelector('[data-pane="paneLibs"]').click();
            return;
        }
        if (!currentIni().trim()) { alert('platformio.ini is empty. Fix it or tap Reset to automatic.'); setState('idle'); return; }
        const ini = withAutoFix(currentIni());
        saveNow();

        const buildId = Date.now().toString(36) + '-' + Math.random().toString(36).slice(2, 8);
        const api = makeApi(user, repo, pat);
        $('btnDownloadBundle').disabled = true;
        changeView('execution');
        term.clear();
        setStatus('Committing', 'warning');
        term.log(`Build ${buildId}`, 'info');
        term.log(`Code: ${codeStatsText()}`, 'info');
        term.log('platformio.ini being sent:\n' + ini, 'info');

        term.log(`Checking branch "${BUILD_BRANCH}"…`, 'info');
        await api.checkBranch();

        let changed = false;
        for (const [path, text] of [[FILE_INI, ini], [FILE_CODE, code]]) {
            term.log(`Writing ${path}…`, 'info');
            const result = await api.putFile(path, text, buildId);
            changed = changed || result !== 'unchanged';
            term.log(result === 'unchanged' ? `${path}: identical to what is already there, no commit needed.` : `${path}: ${result}.`, result === 'unchanged' ? 'info' : 'success');
        }
        if (changed) {
            term.log('Waiting until GitHub shows the new files…', 'info');
            const seen = (await api.waitVisible(FILE_INI, ini)) && (await api.waitVisible(FILE_CODE, code));
            if (!seen) term.log('The new files were not visible yet after 10 seconds. Continuing anyway.', 'warn');
            await sleep(1500);
        }

        setState('triggering');
        setStatus('Triggering', 'warning');
        term.log('Starting the workflow…', 'info');
        const dispatch = await api.call(`/actions/workflows/${WORKFLOW_FILE}/dispatches`, {
            method: 'POST', headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ ref: WORKFLOW_REF, inputs: { branch: BUILD_BRANCH, build_id: buildId } })
        });
        if (!dispatch.ok) {
            let message = await apiError(dispatch, 'Starting the workflow');
            if (dispatch.status === 422 || dispatch.status === 404) message += ' Check that the newest compile.yml is on the main branch.';
            throw new Error(message);
        }

        setState('compiling');
        setStatus('Compiling', 'warning');
        term.log('Workflow started. Looking for the run…', 'info');
        await sleep(3000);
        let runId = null;
        for (let i = 0; i < 20 && !runId; i++) {
            const res = await api.call(`/actions/workflows/${WORKFLOW_FILE}/runs?event=workflow_dispatch&per_page=20`);
            if (!res.ok) throw new Error(await apiError(res, 'Listing workflow runs'));
            const run = ((await res.json()).workflow_runs || []).find(r => (r.display_title || '').includes(buildId));
            if (run) runId = run.id; else await sleep(3000);
        }
        if (!runId) throw new Error('Could not find the workflow run. Check the Actions tab and that the newest compile.yml is on main.');
        term.log(`Run #${runId}: https://github.com/${user}/${repo}/actions/runs/${runId}`, 'info');

        let success = false, lastStatus = '';
        for (;;) {
            const res = await api.call(`/actions/runs/${runId}`);
            if (!res.ok) throw new Error(await apiError(res, 'Reading run status'));
            const run = await res.json();
            if (run.status !== lastStatus) { lastStatus = run.status; term.log(`Build status: ${run.status}`, 'info'); }
            if (run.status === 'completed') { success = run.conclusion === 'success'; break; }
            await sleep(5000);
        }

        // Only trust files that belong to this build, never leftovers from an earlier one.
        const readOutput = async name => {
            const res = await api.call(`/contents/${name}?ref=build-output&t=${buildId}`);
            return res.ok ? fromBase64((await res.json()).content) : null;
        };
        const fresh = ((await readOutput('request_id.txt')) || '').trim() === buildId;
        if (fresh) {
            const log = await readOutput('compilation.log');
            if (log) { term.log('\n--- Compiler log ---', 'info'); term.log(log, 'info'); }
            const finalIni = await readOutput('platformio.ini');
            if (finalIni && finalIni.trim() !== ini.trim()) {
                term.log('\nAuto-fix changed platformio.ini:\n' + finalIni, 'warn');
                if (success && confirm('Auto-fix added libraries and the build passed. Use this platformio.ini from now on?')) {
                    customIni = finalIni; saveNow(); refresh();
                }
            }
        } else {
            term.log(`No log was published for this build. See https://github.com/${user}/${repo}/actions/runs/${runId}`, 'warn');
        }
        if (!success) throw new Error('Compilation failed. See the log above.');

        term.log('\nSuccess! Tap Download Firmware.', 'success');
        setStatus('Finished', 'success');
        if (fresh) lastBuildId = buildId.replace(/[^A-Za-z0-9-]/g, '');
        $('btnDownloadBundle').disabled = !fresh;
        setState('done');
    } catch (e) {
        term.log(`\nStopped: ${e.message}`, 'error');
        setStatus('Failed', 'error');
        setState('failed');
    } finally {
        running = false;
    }
}
const codeStatsText = () => $('codeStats').textContent;

async function downloadFirmware() {
    const api = makeApi($('ghUser').value.trim(), $('ghRepo').value.trim(), $('ghPat').value.trim());
    try {
        if (!lastBuildId) throw new Error('Compile first.');
        const list = await api.call(`/contents?ref=build-output&t=${Date.now()}`);
        if (!list.ok) throw new Error(await apiError(list, 'Reading the build-output branch'));
        const file = (await list.json()).find(f => f.name.startsWith(`firmware-${lastBuildId}.`));
        if (!file) throw new Error('No firmware file was published for this build. Check the log above.');
        const res = await api.call(`/contents/${encodeURIComponent(file.name)}?ref=build-output`, { headers: { Accept: 'application/vnd.github.raw+json' } });
        if (!res.ok) throw new Error(await apiError(res, 'Downloading the firmware'));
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

$('btnCompile').addEventListener('click', runCompilationPipeline);
$('btnDownloadBundle').addEventListener('click', downloadFirmware);
setState('idle');
const ready = initLibraryManager();
