# Word — AI-native word processor (Word clone)

One app only: **AI Docs (docx)**. Forked from [genoffice](https://github.com/genspark-ai/genoffice)
with everything except the Word (docs) app stripped out — no spreadsheets, no slides,
no markdown app, no PDF app.

## What ships

| Artifact                 | Size                 | What it is                                                                                                                                                                                                                                                                                                                               |
| ------------------------ | -------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `Word.exe`               | **~290 KB (< 1 MB)** | One portable file, zero installation. Double-click → the Word clone opens in its **own native app window** (WebView2 engine, ships with Windows 10/11 — Word never opens a web browser, and there is no browser fallback). Runs the built-in AI engine on `127.0.0.1`. Needs internet — the app is served from this repo's GitHub Pages. |
| `word-web.zip`           | ~N MB                | The full web app, for self-hosting or inspection.                                                                                                                                                                                                                                                                                        |
| `AIDocx-…exe` (optional) | ~100 MB+             | The full offline Electron desktop build (`npm run dist:win`).                                                                                                                                                                                                                                                                            |

Grab the latest artifacts from [Releases](../../releases). Every push to `main`
rebuilds both automatically (`.github/workflows/release.yml`) and redeploys the
web app to GitHub Pages at `https://etb190.github.io/word/`.

## Why the exe is under 1 MB and not the whole app

The editor is a 260,000-line renderer (full OOXML engine, layout, AI panel) —
its compressed bundle is several MB. Physics: a Word-clone bundle cannot fit
under 1 MB, so `Word.exe` stays under 1 MB by being a tiny launcher that opens
the exact same app from GitHub Pages in its own app window, with the AI
backend built in. Same interface, same engine, one file, no install.

## What works in the browser build

The Electron desktop app and the web build share the same renderer sources.
`apps/docs/src/renderer/web-shim.ts` implements the desktop bridge with web
platform APIs when no Electron preload is present:

- open/save `.docx` via the File System Access API (handles persist across reloads)
- recents, themes, keyboard overrides, author name, autosave pref → localStorage
- AI chat + streaming → one fixed built-in backend (NVIDIA Nemotron via
  Word.exe's local AI bridge; no keys, no sign-in, nothing to configure)
- print / PDF export → the browser print dialog (same print CSS pages)
- HTML/Markdown export, image save-as, clipboard images → downloads / Clipboard API
- mail merge from CSV, templates, document themes

Desktop-only surfaces (web/image search, password-protected
docx encryption, Zotero, MCP, the CLI, native menus) degrade gracefully with a
message instead of crashing.

## Development

```bash
npm ci                 # Node >= 22.12
npm run dev            # Electron desktop app (docs only)
npm run build:web      # browser bundle -> apps/docs/dist-web
npm test               # unit tests
npm run typecheck      # all workspaces
```

## Repository layout

```
apps/docs          the Word app (Electron main + preload + React renderer)
packages/*         engines the docs app uses:
  docx-engine      OOXML parse/render/edit engine (+ charts/SmartArt via pptx-engine)
  doc2docx, odf2ooxml, hwp2docx, html2docx   legacy .doc / .odt / .hwp / HTML importers
  file-parse       attachment text extraction (docx, .doc, pdf, plain text)
  ai-provider      fixed-backend AI layer (one NVIDIA model, browser-safe fetch streaming)
  ai-search        search + media tools
  agent-core       agent protocol / tool definitions
  ui, i18n, font-metrics, zip-gate, electron-utils, project-store
launcher/          Word.exe source (C, builds with mingw-w64, well under 1 MB)
```

Apache-2.0, same as upstream. See LICENSE and NOTICE.
