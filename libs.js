/* Library detection and lookup. No DOM code here, so it can be tested with Node. */
(function (root) {
    const REGISTRY = 'https://api.registry.platformio.org/v3/search';

    const BOARDS = {
        esp32: { label: 'ESP32 Dev Module', platform: 'espressif32', board: 'esp32dev' },
        uno:   { label: 'Arduino Uno', platform: 'atmelavr', board: 'uno' },
        nano:  { label: 'Arduino Nano (ATmega328P)', platform: 'atmelavr', board: 'nanoatmega328' }
    };

    const words = s => new Set(s.trim().split(/\s+/));

    // C / C++ toolchain headers: never need a library.
    const STANDARD = words(`assert.h ctype.h errno.h float.h inttypes.h limits.h math.h setjmp.h signal.h stdarg.h
        stdbool.h stddef.h stdint.h stdio.h stdlib.h string.h strings.h time.h unistd.h fcntl.h
        algorithm array atomic bitset chrono cmath cstdint cstdio cstdlib cstring deque functional future
        initializer_list iterator limits list map memory mutex new numeric queue set sstream stack string
        thread tuple type_traits unordered_map unordered_set utility vector`);

    // Headers that ship inside the Arduino framework for each platform.
    const BUILTIN = {
        espressif32: words(`Arduino.h Wire.h SPI.h EEPROM.h FS.h SD.h SD_MMC.h SPIFFS.h LittleFS.h FFat.h
            WiFi.h WiFiClient.h WiFiServer.h WiFiUdp.h WiFiAP.h WiFiMulti.h WiFiClientSecure.h NetworkClientSecure.h
            WebServer.h HTTPClient.h HTTPUpdate.h DNSServer.h ESPmDNS.h ArduinoOTA.h Update.h Preferences.h
            Ticker.h BluetoothSerial.h BLEDevice.h BLEServer.h BLEUtils.h BLEScan.h BLE2902.h BLEClient.h
            BLEAdvertisedDevice.h BLEBeacon.h BLEHIDDevice.h USB.h ETH.h AsyncUDP.h NetBIOS.h SimpleBLE.h
            HardwareSerial.h Stream.h Print.h WString.h IPAddress.h Udp.h Client.h Server.h pgmspace.h
            nvs.h nvs_flash.h sdkconfig.h`),
        atmelavr: words(`Arduino.h Wire.h SPI.h EEPROM.h SoftwareSerial.h HID.h HardwareSerial.h Stream.h
            Print.h WString.h IPAddress.h Udp.h Client.h Server.h`)
    };

    function stripComments(code) {
        // Strings are matched first so that "//" inside a string is kept.
        return code.replace(/("(?:\\.|[^"\\\n])*")|\/\*[\s\S]*?\*\/|\/\/[^\n]*/g, (m, str) => str || ' ');
    }

    function findHeaders(code, platform) {
        const found = new Set();
        const re = /^[ \t]*#[ \t]*include[ \t]*[<"]([^>"\n]+)[>"]/gm;
        const clean = stripComments(code);
        let m;
        while ((m = re.exec(clean)) !== null) {
            const h = m[1].trim();
            // Paths such as driver/gpio.h or Fonts/X.h belong to an SDK or a parent library.
            if (h.includes('/') || STANDARD.has(h) || /^(esp_|esp32-)/.test(h)) continue;
            if (BUILTIN[platform] && BUILTIN[platform].has(h)) continue;
            found.add(h);
        }
        return [...found];
    }

    const norm = s => s.toLowerCase().replace(/(library|arduino)/g, '').replace(/[^a-z0-9]/g, '');

    function toCandidate(item) {
        const version = (item.version && item.version.name) || '';
        const owner = (item.owner && item.owner.username) || '';
        return { id: owner + '/' + item.name, name: item.name, version,
                 description: item.description || '', tier: item.tier || 'community' };
    }

    const depLine = c => /^\d+\.\d+\.\d+$/.test(c.version) ? `${c.id}@^${c.version}` : c.id;

    async function registrySearch(query, fetchFn) {
        const url = `${REGISTRY}?query=${encodeURIComponent(query)}&sort=popularity`;
        const res = await (fetchFn || fetch)(url);
        if (!res.ok) throw new Error(`Registry returned HTTP ${res.status}`);
        const data = await res.json();
        return (data.items || []).map(toCandidate);
    }

    /* Resolve one header. confidence: "known" (curated), "match" (name agrees),
       "only" (single result), "check" (a guess the user should review), "none". */
    async function resolveHeader(header, platform, curated, fetchFn) {
        const base = `type:library header:"${header}"`;
        let results = await registrySearch(`${base} framework:arduino platform:${platform}`, fetchFn);
        // Many libraries declare no platform, so retry without that filter.
        if (!results.length) results = await registrySearch(base, fetchFn);

        const stem = norm(header.replace(/\.(h|hpp)$/i, ''));
        const wanted = (curated || {})[header];
        let pick = null, confidence = 'none';
        if (wanted) {
            pick = results.find(r => r.id.toLowerCase() === wanted.toLowerCase())
                || { id: wanted, name: wanted.split('/')[1], version: '', description: 'Built-in shortlist', tier: 'community' };
            confidence = 'known';
        } else if (results.length) {
            const named = results.find(r => norm(r.name) === stem);
            pick = named || results[0];
            confidence = named ? 'match' : results.length === 1 ? 'only' : 'check';
        }
        const alternatives = results.slice(0, 8);
        if (pick && !alternatives.some(a => a.id === pick.id)) alternatives.unshift(pick);
        return { header, pick, confidence, alternatives };
    }

    async function githubSearch(query, fetchFn) {
        const q = encodeURIComponent(`${query} arduino library in:name,description,readme`);
        const res = await (fetchFn || fetch)(`https://api.github.com/search/repositories?q=${q}&sort=stars&per_page=8`);
        if (!res.ok) throw new Error(res.status === 403 || res.status === 429
            ? 'GitHub search rate limit reached. Wait a minute and try again.' : `GitHub returned HTTP ${res.status}`);
        const data = await res.json();
        return (data.items || []).map(r => ({
            id: r.full_name, line: r.clone_url, version: '', tier: `★ ${r.stargazers_count}`,
            description: r.description || ''
        }));
    }

    function generateIni(boardKey, deps) {
        const b = BOARDS[boardKey];
        const lines = [`[env:${b.board}]`, `platform = ${b.platform}`, `board = ${b.board}`, 'framework = arduino'];
        if (boardKey === 'esp32') lines.push('monitor_speed = 115200');
        const unique = [...new Set(deps.map(d => d.trim()).filter(Boolean))];
        if (unique.length) lines.push('lib_deps =', ...unique.map(d => '    ' + d));
        return lines.join('\n') + '\n';
    }

    const api = { BOARDS, findHeaders, resolveHeader, registrySearch, githubSearch, generateIni, depLine };
    if (typeof module !== 'undefined') module.exports = api; else root.Libs = api;
})(this);
