# ⚡ Cloud Compile Sandbox

Write Arduino code in your browser, even on a phone. GitHub Actions compiles it with PlatformIO. No computer needed.

**Boards:** ESP32 Dev Module · Arduino Uno · Arduino Nano

## How it works

```mermaid
flowchart TD
    A["📱 index.html<br/>You write code"] --> B["🔍 libs.js<br/>Finds #include headers<br/>and searches the PlatformIO Registry"]
    B --> C["📝 platformio.ini<br/>You check and edit it"]
    C -->|Tap Compile| D["⚙️ compile.yml<br/>Starts on GitHub Actions"]
    D --> E["🐍 auto_build.py<br/>Runs pio run"]
    E -->|Missing header| F["Find library, add it to lib_deps"]
    F -->|Retry| E
    E -->|Success or stop| G["🌿 build-output branch<br/>Log, and firmware if it passed"]
    G --> A
```

**You never run the Python file yourself.** `compile.yml` runs `python auto_build.py` on GitHub's machine. Python and PlatformIO are installed there automatically.

## Files

| File | Where it goes | What it does |
|---|---|---|
| `index.html` | top level | The app screen |
| `app.js` | top level | Buttons, library list, build tracking |
| `libs.js` | top level | Header detection and library search |
| `library-map.json` | top level | Shortlist of common libraries |
| `auto_build.py` | top level | Builds, and retries after adding a missing library |
| `README.md` | top level | This guide |
| `*.png` | top level | Screenshots |
| `compile.yml` | `.github/workflows/` | The GitHub Actions workflow |

> **Why is `compile.yml` in a folder?** GitHub only runs workflows stored in `.github/workflows/`. At the top level it does nothing.

## Setup

1. **Upload the files.** Unzip, then choose **Add file → Upload files** in your repo. Upload everything, keeping `.github/workflows/compile.yml` in its folders, and commit to `main`. Dragging the unzipped contents from a computer keeps the folders.
2. **Check the workflow.** Open [compile.yml](https://github.com/prapanbiswas/cloud-compile-sandbox/edit/main/.github/workflows/compile.yml) and confirm it contains `python auto_build.py`. If it doesn't (phones often skip the hidden `.github` folder), replace all its text with the new version and commit. Don't leave a second `compile.yml` at the top level.
3. **Turn on the web page** (skip if you already host it). Go to **Settings → Pages → Deploy from a branch**, choose `main` and `/ (root)`, and save. The app should appear at <https://prapanbiswas.github.io/cloud-compile-sandbox/>.
4. **Create a token.** Open [new fine-grained token](https://github.com/settings/personal-access-tokens/new):
   - Repository access: **Only select repositories → cloud-compile-sandbox**
   - Permissions: **Actions: Read and write**, **Contents: Read-only**
5. **Open the app**, tap ☰ and paste the token. Your username and repo name are already filled in.

🔒 The token is saved in your browser. Never put it in a file in this repo. Anyone using your browser may be able to read it. GitHub Pages sites under the same `prapanbiswas.github.io` address also share this storage.

## Using it

| 1. Check libraries | 2. Check platformio.ini |
|---|---|
| ![Libraries tab](screenshot-libraries.png) | ![platformio.ini tab](screenshot-ini.png) |

*Screenshots use sample search results.*

1. Paste your sketch in **Code**.
2. In **Libraries**, check each match. Choose one where asked.
3. Missing something? Search PlatformIO or GitHub, or paste `owner/Name@^1.0.0` or a Git link.
4. Check **platformio.ini**. If you edit it, your version stays until you tap **Reset to automatic**.
5. Tap **Compile**. When it passes, tap **Download Build Bundle**.

## What you download

| Board | Files |
|---|---|
| ESP32 | `firmware.bin`, `bootloader.bin`, `partitions.bin`, `boot_app0.bin`, `flash_offsets.txt` |
| Uno / Nano | `firmware.hex` |

The ZIP also has the log and the final `platformio.ini`. For `esp32dev` with default settings:

| Address | File |
|---|---|
| `0x1000` | `bootloader.bin` |
| `0x8000` | `partitions.bin` |
| `0xe000` | `boot_app0.bin` |
| `0x10000` | `firmware.bin` |

## Problems

| What you see | What to try |
|---|---|
| `401` or `403` when compiling | Check the token, its expiry and permissions |
| `404` when compiling | Check username, repo name, token access and the workflow location |
| `422` when compiling | `compile.yml` on `main` may still be the old one |
| Could not find the workflow run | Check the **Actions** tab |
| `auto_build.py`: No such file | Upload it to the top level |
| Library lookup fails | Paste the library line by hand |
| No safe automatic choice | Pick a library from the suggestions in the log |

## Limits

- One code file only. Your own extra `.h` and `.cpp` files aren't supported yet.
- Very large sketches exceed GitHub's workflow input limit.
- Not every library is in the registry, and not every GitHub repo builds.
- Auto-fix adds at most 6 libraries per build. Check what it added.
- Only use libraries you trust.
