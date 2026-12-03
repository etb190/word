/**
 * Browser implementation of the DesktopApi bridge.
 *
 * Under Electron the preload script exposes `window.desktop` backed by IPC.
 * In a plain browser (the GitHub Pages web build opened by the Word.exe
 * launcher, or any modern browser) this module installs the same interface
 * backed by web platform APIs instead:
 *
 *   - file open/save  → File System Access API (download fallback)
 *   - recents/handles → IndexedDB (handles are re-attachable across reloads)
 *   - settings/prefs  → localStorage
 *   - AI chat/stream  → @genoffice/ai-provider's fetch-based providers, called
 *     in-process with the same chunk protocol the main process emits
 *   - print / export  → window.print() (the document print CSS produces the
 *     same pages) and blob downloads
 *
 * Windows-only surfaces (Zotero, the shell's tab strip, MCP, the CLI, file
 * encryption, native menus) answer with safe no-ops so every call site keeps
 * working; the app degrades instead of crashing.
 */
import {
  AiCreditsError,
  DEFAULT_MAX_OUTPUT_TOKENS,
  chatForProvider,
  defaultAiSettings,
  resolveAiSettings,
  streamForProvider,
} from '@genoffice/ai-provider/browser'
import type {
  AiProviderConfig,
  AiSettings,
  AiStreamChunk,
  AiStreamRequest,
  GenSparkAccountStatus,
} from '@genoffice/ai-provider/browser'
import { mergeDataFromRows } from '@genoffice/docx-engine'
import { DEFAULT_AI_PANEL_PREFS, type AiPanelPrefs } from '@genoffice/ui'
import type { ChatMessage } from '@genoffice/project-store'
import type { DesktopApi, OpenDocxResult } from '../shared/ipc'
import type { KeyOverrides } from '../shared/keybindings'

/* File System Access API pickers are Chromium-only and not yet in TS DOM lib. */
declare global {
  interface Window {
    showOpenFilePicker?: (options?: any) => Promise<FileSystemFileHandle[]>
    showSaveFilePicker?: (options?: any) => Promise<FileSystemFileHandle>
  }
}

const DOCX_MIME = 'application/vnd.openxmlformats-officedocument.wordprocessingml.document'
const DOCX_ACCEPT: any = {
  description: 'Word Document',
  accept: { [DOCX_MIME]: ['.docx'] },
}

/* ------------------------------------------------------------------ storage */

const store = {
  get<T>(key: string, fallback: T): T {
    try {
      const raw = localStorage.getItem(`wordweb.${key}`)
      return raw === null ? fallback : (JSON.parse(raw) as T)
    } catch {
      return fallback
    }
  },
  set(key: string, value: unknown): void {
    try {
      localStorage.setItem(`wordweb.${key}`, JSON.stringify(value))
    } catch {
      /* private mode / quota: preferences degrade to session-only */
    }
  },
}

/** tiny IndexedDB key-value store: FileSystemFileHandles survive reloads here */
function idb(): Promise<IDBDatabase> {
  return new Promise((resolve, reject) => {
    const open = indexedDB.open('wordweb', 1)
    open.onupgradeneeded = () => open.result.createObjectStore('kv')
    open.onsuccess = () => resolve(open.result)
    open.onerror = () => reject(open.error)
  })
}

async function idbPut(key: string, value: unknown): Promise<void> {
  try {
    const db = await idb()
    const tx = db.transaction('kv', 'readwrite')
    tx.objectStore('kv').put(value, key)
  } catch {
    /* handle persistence is best-effort */
  }
}

async function idbGet<T>(key: string): Promise<T | undefined> {
  try {
    const db = await idb()
    return await new Promise((resolve, reject) => {
      const req = db.transaction('kv').objectStore('kv').get(key)
      req.onsuccess = () => resolve(req.result as T | undefined)
      req.onerror = () => reject(req.error)
    })
  } catch {
    return undefined
  }
}

async function idbDel(key: string): Promise<void> {
  try {
    const db = await idb()
    db.transaction('kv', 'readwrite').objectStore('kv').delete(key)
  } catch {
    /* best-effort */
  }
}

/* --------------------------------------------------------------- drafts ---
 *
 * The browser build has no default folder to write into (the desktop's
 * saveDocxNew writes silently; the web's only disk is the picker dialog), so
 * the autosave of a never-saved document parks its bytes here instead of
 * putting a dialog in the user's hands. The draft's own law, end to end:
 *
 *   - it saves itself (the autosave tick, window blur, an AI run, the 2.5s
 *     post-edit flush) — no dialog, ever, until the user chooses Save
 *   - it survives anything short of the owner's hand: a reload, the app
 *     closing, the machine shutting down — the next launch puts it back
 *   - it dies only when the tab that owns it closes (the docsy2 host runs
 *     __wordHostClosed on the page first) or another file takes its place
 *
 * The seat is the TAB's, not one unsaved document's: a file the user opened,
 * a save that landed on the PC — every state the tab reaches rides the same
 * key with the file's path in it, so a restart puts the tab back exactly the
 * way it was left, scroll and caret included. That is the 100% state law:
 * whether the user saved to disk or never did, the tab's document comes back.
 *
 * Each docsy2 word tab lives under its own key: the host opens the app at
 * #wtab=<id>, so two tabs typing two documents keep two drafts. */

const DRAFT_IDB_KEY = `draft:${wtabId() ?? 'app'}`

/** the host's tab id: the docsy2 deck names every word tab #wtab=<id> */
function wtabId(): string | null {
  return /(?:^|[#&])wtab=(\d+)/.exec(location.hash || '')?.[1] ?? null
}

interface DraftBlob {
  name: string
  bytes: ArrayBuffer
  hash: string
  at: number
  /** the file this document lives in (an open, a save to the PC) — a draft
   *  carrying it restores as the file-backed document it is, not pathless */
  path?: string
  /** the viewport the reader left: the scroller's position */
  scroll?: { top: number; left: number }
  /** the caret's DOM seat: index paths from .ProseMirror down, plus offsets */
  caret?: { anchor: number[]; anchorOffset: number; head: number[] } | null
}

async function putDraft(name: string, data: ArrayBuffer, path?: string): Promise<boolean> {
  try {
    const hash = await sha256Hex(new Uint8Array(data))
    const blob: DraftBlob = { name, bytes: data, hash, at: Date.now(), ...(path ? { path } : {}) }
    await idbPut(DRAFT_IDB_KEY, blob)
    return true
  } catch {
    return false
  }
}

/** the viewport-only re-file: the bytes stay whatever the last push left */
async function patchDraftViewport(
  scroll: DraftBlob['scroll'],
  caret: DraftBlob['caret'],
): Promise<void> {
  try {
    const d = await idbGet<DraftBlob>(DRAFT_IDB_KEY)
    if (!d?.bytes?.byteLength) return
    await idbPut(DRAFT_IDB_KEY, { ...d, at: Date.now(), scroll, caret })
  } catch {
    /* best-effort */
  }
}

async function clearDraft(): Promise<void> {
  await idbDel(DRAFT_IDB_KEY)
}

// the host's tab-close hand: docsy2 runs this on a word webview before it
// closes it — "we got rid of it", the draft's life ends with its tab. The
// promise rides back to the host: its close script RETURNS it, so the
// surface only closes after the delete has actually landed.
;(window as any).__wordHostClosed = () => idbDel(DRAFT_IDB_KEY)

// a deliberate New (or the boot-blank fallback): the tab's document is being
// replaced — the old seat dies here, or a restart would bring the replaced
// document back instead of the blank the user asked for
;(window as any).__wordNewDoc = () => {
  void clearDraft()
}

/* the viewport's own pushes: the scroll position and the caret's seat ride
   the same key as the bytes, captured straight from the live DOM (no editor
   internals needed) and re-filed with a debounce, so every little change
   lands with the document */

let viewportTimer = 0

function pushViewportSoon(): void {
  window.clearTimeout(viewportTimer)
  viewportTimer = window.setTimeout(() => {
    const { scroll, caret } = readViewport()
    void patchDraftViewport(scroll, caret)
  }, 400)
}

/** the scroller that moves the pages: the nearest scrollable ancestor of the paper */
function editorScroller(): HTMLElement | null {
  const pm = document.querySelector('.ProseMirror')
  let el: HTMLElement | null = pm ? pm.parentElement : null
  while (el && el !== document.body) {
    const style = getComputedStyle(el)
    const moves =
      /(auto|scroll|overlay)/.test(style.overflowY) && el.scrollHeight > el.clientHeight + 2
    if (moves) return el
    el = el.parentElement
  }
  return null
}

/** index-path from .ProseMirror down to a node, and back */
function nodePathIn(pm: Element, node: Node): number[] | null {
  const path: number[] = []
  let cur: Node | null = node
  while (cur && cur !== pm) {
    const parent: Node | null = cur.parentNode
    if (!parent) return null
    let i = 0
    for (let sib: Node | null = parent.firstChild; sib; sib = sib.nextSibling) {
      if (sib === cur) break
      i++
    }
    path.unshift(i)
    cur = parent
  }
  return cur === pm ? path : null
}

function nodeAtPath(pm: Element, path: number[]): Node | null {
  let cur: Node = pm
  for (const i of path) {
    let sib: Node | null = cur.firstChild
    for (let k = 0; k < i && sib; k++) sib = sib.nextSibling
    if (!sib) return null
    cur = sib
  }
  return cur
}

function editorHasFocus(): boolean {
  const sel = window.getSelection()
  const pm = document.querySelector('.ProseMirror')
  return !!(pm && sel && sel.anchorNode && pm.contains(sel.anchorNode))
}

function readViewport(): { scroll: DraftBlob['scroll']; caret: DraftBlob['caret'] } {
  const sc = editorScroller()
  const scroll = sc ? { top: sc.scrollTop, left: sc.scrollLeft } : undefined
  const pm = document.querySelector('.ProseMirror')
  const sel = window.getSelection()
  let caret: DraftBlob['caret'] = null
  if (pm && sel && sel.rangeCount > 0 && pm.contains(sel.anchorNode)) {
    const anchor = nodePathIn(pm, sel.anchorNode as Node)
    const head = nodePathIn(pm, sel.focusNode as Node)
    if (anchor && head) caret = { anchor, anchorOffset: sel.anchorOffset, head }
  }
  return { scroll, caret }
}

/** put the viewport back after a draft opened: the scroll finds its page
    again and the caret lands where the reader left it (a document that
    changed shape in between clamps the seat, never throws) */
function restoreViewportSoon(): void {
  void idbGet<DraftBlob>(DRAFT_IDB_KEY).then((target) => {
    if (!target) return
    let tries = 0
    const tick = () => {
      tries++
      const pm = document.querySelector('.ProseMirror')
      const sc = editorScroller()
      if (!pm || !sc) {
        if (tries < 40) window.setTimeout(tick, 250)
        return
      }
      if (target.scroll) sc.scrollTop = target.scroll.top
      const caret = target.caret
      if (caret) {
        try {
          const anchorNode = nodeAtPath(pm, caret.anchor)
          const headNode = nodeAtPath(pm, caret.head)
          if (anchorNode && headNode) {
            const range = document.createRange()
            const aOff = Math.min(
              caret.anchorOffset,
              anchorNode.nodeType === 3
                ? (anchorNode as Text).length
                : anchorNode.childNodes.length || 1,
            )
            range.setStart(anchorNode, aOff)
            if (headNode === anchorNode) range.setEnd(anchorNode, aOff)
            else range.setEnd(headNode, 0)
            const sel = window.getSelection()
            sel?.removeAllRanges()
            sel?.addRange(range)
          }
        } catch {
          /* a changed document may not hold the old seat — the caret lands at start */
        }
      }
    }
    window.setTimeout(tick, 200)
  })
}

/** tab out, tab back: the caret comes back with the window — the editor
 *  element takes focus again (the host's MoveFocus only refocuses the
 *  webview; without this the keystrokes had nowhere to land) */
function installFocusRestore(): void {
  window.addEventListener('focus', () => {
    const pm = document.querySelector<HTMLElement>('.ProseMirror')
    if (!pm || !document.body.contains(pm)) return
    if (!editorHasFocus()) restoreViewportSoon()
    const active = document.activeElement
    const inField =
      active &&
      active !== document.body &&
      (active.tagName === 'INPUT' || active.tagName === 'TEXTAREA' || active.tagName === 'SELECT')
    if (!inField && !pm.contains(active)) pm.focus({ preventScroll: true })
  })
}

/** the viewport's own pushes: any scroll or selection change re-files the seat */
function installViewportCapture(): void {
  window.addEventListener(
    'scroll',
    (e) => {
      const t = e.target
      if (t instanceof Element && t.contains(document.querySelector('.ProseMirror'))) {
        pushViewportSoon()
      }
    },
    true,
  )
  document.addEventListener('selectionchange', () => {
    if (editorHasFocus()) pushViewportSoon()
  })
  window.addEventListener('pagehide', () => {
    // last gasp: file the seat as it stands (best-effort; the debounced
    // pushes above keep the window of loss a fraction of a second)
    const { scroll, caret } = readViewport()
    void patchDraftViewport(scroll, caret)
  })
}

/* ------------------------------------------------------------------- helpers */

function listeners<T>(): { emit: (v: T) => void; subscribe: (fn: (v: T) => void) => () => void } {
  const set = new Set<(v: T) => void>()
  return {
    emit: (v) => set.forEach((fn) => fn(v)),
    subscribe: (fn) => {
      set.add(fn)
      return () => set.delete(fn)
    },
  }
}

function bytesToBase64(bytes: Uint8Array): string {
  let out = ''
  const chunk = 0x8000
  for (let i = 0; i < bytes.length; i += chunk) {
    out += String.fromCharCode(...bytes.subarray(i, i + chunk))
  }
  return btoa(out)
}

async function sha256Hex(bytes: Uint8Array): Promise<string> {
  const digest = await crypto.subtle.digest('SHA-256', bytes.slice().buffer as ArrayBuffer)
  return [...new Uint8Array(digest)].map((b) => b.toString(16).padStart(2, '0')).join('')
}

/** trigger a browser download (the save-file-picker fallback) */
function downloadBlob(blob: Blob, name: string): void {
  const url = URL.createObjectURL(blob)
  const a = document.createElement('a')
  a.href = url
  a.download = name
  document.body.appendChild(a)
  a.click()
  a.remove()
  setTimeout(() => URL.revokeObjectURL(url), 30_000)
}

async function readHandleBytes(handle: FileSystemFileHandle): Promise<Uint8Array> {
  const file = await handle.getFile()
  return new Uint8Array(await file.arrayBuffer())
}
void readHandleBytes

interface PickedFile {
  file: File
  /** null when the legacy <input> fallback was used (no writable handle) */
  handle: FileSystemFileHandle | null
}

/** one user gesture, one picker; falls back to <input type=file> elsewhere */
async function pickFile(accept: Record<string, string[]>, multiple = false): Promise<PickedFile[]> {
  if (window.showOpenFilePicker) {
    const handles = await window.showOpenFilePicker({
      types: [{ description: 'Files', accept }],
      multiple,
    })
    return Promise.all(handles.map(async (handle) => ({ file: await handle.getFile(), handle })))
  }
  return new Promise((resolve) => {
    const input = document.createElement('input')
    input.type = 'file'
    const exts = Object.values(accept)
      .flat()
      .map((e) => e.replace(/^\./, ''))
      .join(',')
    if (exts) input.accept = exts
    input.multiple = multiple
    input.onchange = () => {
      resolve([...(input.files ?? [])].map((file) => ({ file, handle: null })))
    }
    input.oncancel = () => resolve([])
    input.click()
  })
}

/** Chromium save picker (writable handle); other browsers download instead */
async function saveBytes(
  defaultName: string,
  data: ArrayBuffer,
  accept: any = DOCX_ACCEPT,
): Promise<{ ok: boolean; path?: string; error?: string }> {
  if (window.showSaveFilePicker) {
    try {
      const handle = await window.showSaveFilePicker({
        suggestedName: defaultName,
        types: [accept],
      })
      const writable = await handle.createWritable()
      await writable.write(data)
      await writable.close()
      await idbPut(`handle:${handle.name}`, handle)
      pushRecent(handle.name)
      currentDocPath = handle.name
      return { ok: true, path: handle.name }
    } catch (err) {
      if ((err as DOMException)?.name === 'AbortError') return { ok: false }
      return { ok: false, error: err instanceof Error ? err.message : String(err) }
    }
  }
  downloadBlob(
    new Blob([data], { type: accept === DOCX_ACCEPT ? DOCX_MIME : 'application/octet-stream' }),
    defaultName,
  )
  return { ok: true, path: defaultName }
}

function pushRecent(path: string): void {
  const recents = store.get<string[]>('recent-files', []).filter((p) => p !== path)
  recents.unshift(path)
  store.set('recent-files', recents.slice(0, 20))
}

/** the open document's virtual path, for the Properties dialog's file info */
let currentDocPath: string | null = null

/* --------------------------------------------------- the open/save core */

const recent = () => store.get<string[]>('recent-files', [])

async function openPickedDocx(picked: PickedFile): Promise<OpenDocxResult> {
  const { file, handle } = picked
  const bytes = new Uint8Array(await file.arrayBuffer())
  await idbPut(`handle:${file.name}`, handle)
  if (handle) pushRecent(file.name)
  // ECMA-376 encrypted packages are OLE2/CFB — decryption needs the desktop app
  if (bytes[0] === 0xd0 && bytes[1] === 0xcf && bytes[2] === 0x11 && bytes[3] === 0xe0) {
    return { needsPassword: true, path: file.name, name: file.name }
  }
  // a real file takes the stage: the tab's seat follows it — the tab's whole
  // state rides the same key, so a restart puts the tab back exactly the way
  // it was left (the opened document, whatever the reader had done to it)
  void putDraft(file.name, bytes.buffer as ArrayBuffer, file.name)
  currentDocPath = file.name
  const dataUrl = URL.createObjectURL(new Blob([bytes], { type: DOCX_MIME }))
  return {
    path: file.name,
    name: file.name,
    dataUrl,
    // the bytes ride along: loadFile takes this shortcut instead of fetching
    // the blob: URL back (one less hop, and the open works even where a
    // fetch(blob:) would be refused)
    bytes: bytes.buffer as ArrayBuffer,
    hash: await sha256Hex(bytes),
  }
}

/* ------------------------------------------------------- merge data source */

/** RFC 4180 CSV rows (same semantics as the main-process mail-merge reader) */
function parseCsv(text: string): string[][] {
  const rows: string[][] = []
  let row: string[] = []
  let field = ''
  let inQuotes = false
  let i = 0
  const pushField = () => {
    row.push(field)
    field = ''
  }
  const pushRow = () => {
    pushField()
    rows.push(row)
    row = []
  }
  while (i < text.length) {
    const ch = text[i]
    if (inQuotes) {
      if (ch === '"') {
        if (text[i + 1] === '"') {
          field += '"'
          i += 2
          continue
        }
        inQuotes = false
        i += 1
        continue
      }
      field += ch
      i += 1
      continue
    }
    if (ch === '"' && field === '') {
      inQuotes = true
      i += 1
      continue
    }
    if (ch === ',') {
      pushField()
      i += 1
      continue
    }
    if (ch === '\r' || ch === '\n') {
      if (ch === '\r' && text[i + 1] === '\n') i += 1
      pushRow()
      i += 1
      continue
    }
    field += ch
    i += 1
  }
  if (field !== '' || row.length > 0) pushRow()
  return rows
}

function namedHeaders(rows: readonly (readonly string[])[]): readonly (readonly string[])[] {
  const header = rows[0]
  if (!header) return []
  const seen = new Map<string, number>()
  const names = header.map((raw, index) => {
    const name = raw.trim() || `Column${index + 1}`
    const count = seen.get(name) ?? 0
    seen.set(name, count + 1)
    return count === 0 ? name : `${name}${count + 1}`
  })
  return [names, ...rows.slice(1)]
}

/* ------------------------------------------------------------ attachments */

/** files handed over by drag&drop / paste, keyed by the fake path returned to the renderer */
const webFiles = new Map<string, File>()
let webFileSeq = 0

const TEXT_ATTACH_EXTS = new Set([
  'txt',
  'md',
  'markdown',
  'csv',
  'tsv',
  'json',
  'xml',
  'html',
  'htm',
  'log',
])
const ATTACH_IMAGE_EXTS = new Set(['png', 'jpg', 'jpeg', 'gif', 'webp'])

/* ------------------------------------------------------------- AI streaming */

/**
 * AI runs on one fixed backend (NVIDIA Nemotron — see the fixed config in
 * @genoffice/ai-provider). The hosted page cannot reach the NVIDIA gateway
 * directly: the gateway serves a strict origin allowlist, so every fetch is
 * refused by CORS. Word.exe therefore hosts a tiny local AI bridge that
 * injects the API key and forwards the calls. This shim probes the bridge's
 * known ports once and rewrites the fixed config's base URL onto it; when
 * the app is not running, AI answers with a clear error instead of a
 * network failure.
 */
const AI_BRIDGE_PORTS = [8791, 8792, 8793, 8794, 8795, 8796, 8797, 8798, 8799]
const AI_NO_BRIDGE_ERROR =
  'AI is built into the Word app — start (or restart) Word and try again here'

let aiBridgeProbe: Promise<string | null> | null = null
let aiBridgeBase: string | null | undefined // undefined = not probed yet

async function probeAiBridge(): Promise<string | null> {
  for (const port of AI_BRIDGE_PORTS) {
    try {
      const controller = new AbortController()
      const timer = setTimeout(() => controller.abort(), 800)
      const resp = await fetch(`http://127.0.0.1:${port}/ai/health`, {
        signal: controller.signal,
      })
      clearTimeout(timer)
      if (!resp.ok) continue
      const data = (await resp.json()) as { bridge?: string }
      if (data.bridge === 'word') return `http://127.0.0.1:${port}`
    } catch {
      /* nothing listens on this port */
    }
  }
  return null
}

/** single-flight probe; the result is cached for the session (null included) */
function aiBridgeOnce(): Promise<string | null> {
  if (aiBridgeBase !== undefined) return Promise.resolve(aiBridgeBase)
  aiBridgeProbe ??= probeAiBridge().then((base) => {
    aiBridgeBase = base
    aiBridgeProbe = null
    return base
  })
  return aiBridgeProbe
}

/**
 * The wire config for one AI call: the fixed provider config with its base
 * URL rewritten onto the local bridge, or the error the UI should show.
 */
async function bridgeConfig(
  settings: AiSettings,
): Promise<{ config: AiProviderConfig } | { error: string }> {
  const config = settings.providers?.custom
  if (!config) return { error: 'AI is not configured' }
  const bridge = await aiBridgeOnce()
  if (!bridge) return { error: AI_NO_BRIDGE_ERROR }
  return { config: { ...config, baseUrl: `${bridge}/v1` } }
}

const streamChunks = listeners<AiStreamChunk>()
const activeStreams = new Map<string, AbortController>()

async function runAiStream(
  request: AiStreamRequest,
  send: (chunk: AiStreamChunk) => void,
): Promise<void> {
  const settings: AiSettings = resolveAiSettings(request.settings, defaultAiSettings())
  const { requestId } = request
  const resolved = await bridgeConfig(settings)
  if ('error' in resolved) {
    send({ requestId, type: 'error', error: resolved.error })
    return
  }
  const config = resolved.config
  const tools = request.tools ?? []
  const maxTokens = request.maxTokens ?? settings.maxOutputTokens ?? DEFAULT_MAX_OUTPUT_TOKENS
  const controller = new AbortController()
  activeStreams.set(requestId, controller)
  let lastPing = 0
  const ping = () => {
    const now = Date.now()
    if (now - lastPing < 5_000) return
    lastPing = now
    send({ requestId, type: 'ping' })
  }
  try {
    let stopReason: string | undefined
    await streamForProvider('custom', config, request.system, request.messages, tools, maxTokens, {
      signal: controller.signal,
      onDelta: (text) => send({ requestId, type: 'delta', text }),
      onReasoningDelta: (text) => send({ requestId, type: 'reasoning', text }),
      onToolCall: (toolCall) => send({ requestId, type: 'tool-call', toolCall }),
      onActivity: ping,
      onStopReason: (reason) => {
        stopReason = reason
      },
      onUsage: (usage) => send({ requestId, type: 'usage', usage }),
    })
    send({ requestId, type: 'done', stopReason })
  } catch (err) {
    if (controller.signal.aborted) {
      send({ requestId, type: 'done' })
    } else {
      send({
        requestId,
        type: 'error',
        error: err instanceof Error ? err.message : String(err),
        ...(err instanceof AiCreditsError ? { errorCode: 'credits' as const } : {}),
      })
    }
  } finally {
    activeStreams.delete(requestId)
  }
}

/* ------------------------------------------------------------ close guard */

const closeGuard = { dirty: false, autoSave: false }

function installCloseGuard(): void {
  window.addEventListener('beforeunload', (e) => {
    if (closeGuard.dirty && !closeGuard.autoSave) {
      e.preventDefault()
      e.returnValue = ''
    }
  })
}

/* ------------------------------------------------------------- the bridge */

const languageChanged = listeners<
  'zh' | 'en' | 'ja' | 'ko' | 'fr' | 'de' | 'es' | 'th' | 'id' | 'ru' | 'ar'
>()
const themeChanged = listeners<'light' | 'dark' | 'system'>()
const docThemeChanged = listeners<'follow' | 'light' | 'dark'>()
const unitChanged = listeners<unknown>()
const autoSaveChanged = listeners<{ on: boolean; updatedAt: number }>()
const authorChanged = listeners<string>()
const aiPanelPrefsChanged = listeners<AiPanelPrefs>()
const aiSettingsChanged = listeners<void>()
const keyOverridesChanged = listeners<unknown>()

const LANGS = ['zh', 'en', 'ja', 'ko', 'fr', 'de', 'es', 'th', 'id', 'ru', 'ar'] as const
type Lang = (typeof LANGS)[number]

function currentLanguage(): Lang {
  const stored = store.get<string>('language', '')
  if ((LANGS as readonly string[]).includes(stored)) return stored as Lang
  const nav = (navigator.language || 'en').toLowerCase()
  return (LANGS.find((l) => nav.startsWith(l)) ?? 'en') as Lang
}

function currentAiPanelPrefs(): AiPanelPrefs {
  return { ...DEFAULT_AI_PANEL_PREFS, ...store.get<Partial<AiPanelPrefs>>('ai-panel-prefs', {}) }
}

function currentAiSettings(): AiSettings {
  const stored = store.get<Record<string, unknown>>('ai-settings', {})
  return resolveAiSettings(stored, defaultAiSettings())
}

const api: DesktopApi = {
  getLanguage: () => Promise.resolve(currentLanguage()),
  getSystemLocale: () => Promise.resolve(navigator.language || 'en-US'),
  onLanguageChanged: (handler) => languageChanged.subscribe(handler),
  getTheme: () => Promise.resolve(store.get<'light' | 'dark' | 'system'>('theme', 'system')),
  onThemeChanged: (handler) => themeChanged.subscribe(handler),
  getDocumentTheme: () =>
    Promise.resolve(store.get<'follow' | 'light' | 'dark'>('doc-theme', 'follow')),
  onDocumentThemeChanged: (handler) => docThemeChanged.subscribe(handler),
  getMeasurementUnit: () => Promise.resolve(store.get<string | null>('measurement-unit', null)),
  setMeasurementUnit: (unit) => {
    store.set('measurement-unit', unit)
    unitChanged.emit(unit)
    return Promise.resolve(unit)
  },
  onMeasurementUnitChanged: (handler) => unitChanged.subscribe(handler),
  getAutoSaveDefault: () =>
    Promise.resolve(
      store.get<{ on: boolean; updatedAt: number }>('auto-save-default', {
        on: false,
        updatedAt: 0,
      }),
    ),
  onAutoSaveDefaultChanged: (handler) => autoSaveChanged.subscribe(handler),
  getAuthorName: () => Promise.resolve(store.get<string>('author-name', '')),
  onAuthorNameChanged: (handler) => authorChanged.subscribe(handler),
  getAiPanelPrefs: () => Promise.resolve(currentAiPanelPrefs()),
  setAiPanelPrefs: (patch) => {
    const prefs = { ...currentAiPanelPrefs(), ...patch }
    store.set('ai-panel-prefs', prefs)
    aiPanelPrefsChanged.emit(prefs)
    return Promise.resolve(prefs)
  },
  onAiPanelPrefsChanged: (handler) => aiPanelPrefsChanged.subscribe(handler),
  onChromePressed: () => () => {},

  zoteroAvailable: () => Promise.resolve(false),
  zoteroCommand: () =>
    Promise.resolve({
      ok: false,
      errorCode: 'unsupported-command' as const,
      error: 'Zotero needs the desktop app',
    }),
  onZoteroRequest: () => () => {},
  respondToZotero: () => {},

  openDocx: async () => {
    const picked = await pickFile({ [DOCX_MIME]: ['.docx'] })
    if (!picked.length) return null
    return openPickedDocx(picked[0])
  },
  openDocxPath: async (path) => {
    const handle = await idbGet<FileSystemFileHandle>(`handle:${path}`)
    if (!handle) return null
    try {
      const perm = (await (handle as any).queryPermission?.({ mode: 'read' })) ?? 'granted'
      if (perm === 'prompt') {
        const granted = (await (handle as any).requestPermission({ mode: 'read' })) === 'granted'
        if (!granted) return null
      }
      return await openPickedDocx({ file: await handle.getFile(), handle })
    } catch {
      return null
    }
  },
  confirmDocumentReplace: () => Promise.resolve(true),
  convertAltChunkHtml: () => Promise.resolve(null),
  setDocPassword: () => Promise.resolve({ ok: false }),
  docPasswordIntentRevision: () => Promise.resolve(0),
  discardDocPasswordIntents: () => Promise.resolve({ ok: true }),
  consumePendingOpenDocx: async () => {
    // the draft IS the pending open: the tab's own seat comes back here on the
    // next launch, exactly as the reader left it — a pathless document keeps
    // its never-saved life (draft:true), a document the PC holds comes back
    // file-backed (the seat carries its path), and both restore the viewport
    // (scroll + caret) once the editor mounts
    const d = await idbGet<DraftBlob>(DRAFT_IDB_KEY)
    if (!d?.bytes?.byteLength) return null
    restoreViewportSoon()
    return d.path
      ? {
          path: d.path,
          name: d.name || d.path,
          dataUrl: URL.createObjectURL(new Blob([d.bytes], { type: DOCX_MIME })),
          bytes: d.bytes,
          hash: d.hash || '',
        }
      : {
          path: '',
          name: d.name || 'Draft.docx',
          dataUrl: URL.createObjectURL(new Blob([d.bytes], { type: DOCX_MIME })),
          bytes: d.bytes,
          hash: d.hash || '',
          draft: true,
        }
  },
  consumeNewBlankDoc: () => Promise.resolve(false),
  consumeAiDocContent: () => Promise.resolve(null),
  consumeHeadlessExport: () => Promise.resolve(null),
  headlessExportDone: () => {},
  createDocument: () =>
    Promise.resolve({
      ok: false,
      error: 'Creating files needs the desktop app — copy the content into a new document instead',
    }),
  onOpenDocx: () => () => {},
  onRenamedDocx: () => () => {},

  saveDocx: async (path, data, auto) => {
    const handle = await idbGet<FileSystemFileHandle>(`handle:${path}`)
    if (!handle) {
      // no writable handle in this session (picked before a reload): Save As —
      // but an AUTOSAVE must never put a dialog in the user's way (it fires on
      // a timer and on window blur, which read as "randomly asking to save");
      // it stays dirty and the next explicit save (Ctrl+S, the ribbon) picks
      const result = auto
        ? { ok: false as const, error: 'autosave has no writable handle' }
        : await saveBytes(path, data)
      return { ok: result.ok, error: result.error }
    }
    try {
      const perm = (await (handle as any).queryPermission?.({ mode: 'readwrite' })) ?? 'granted'
      if (perm === 'prompt') {
        // same rule when the handle exists but its grant went stale across a
        // reload: requesting it pops a dialog, so an autosave defers instead
        if (auto) return { ok: false, error: 'autosave lacks write permission' }
        const granted =
          (await (handle as any).requestPermission({ mode: 'readwrite' })) === 'granted'
        if (!granted) return { ok: false, error: 'write permission denied' }
      }
      const writable = await handle.createWritable()
      await writable.write(data)
      await writable.close()
      pushRecent(path)
      currentDocPath = path
      // the tab's seat follows the file: a restart reopens this exact state
      void putDraft(path, data, path)
      return { ok: true }
    } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : String(err) }
    }
  },
  writeRecoveryCopy: async (path, data) => {
    // the web build's crash-recovery copy IS the tab's seat: the 30s tick (and
    // the post-edit flush) serialize the document and hand the bytes here —
    // every change of a file-backed document rides out even with autosave off
    await putDraft(path.split(/[\\/]/).pop() || path, data, path)
    return { ok: true }
  },
  onTeardown: () => () => {},
  armContextMenu: () => {},
  claimContextMenu: () => {},
  onContextMenuRequest: () => () => {},

  spellAddWord: () => Promise.resolve(true),
  spellIgnoreWord: () => Promise.resolve(true),
  spellResetIgnored: () => Promise.resolve(),
  spellReplace: () => Promise.resolve(),
  spellIsMisspelled: () => false,
  spellSuggestions: () => [],
  spellLanguages: () => Promise.resolve({ active: ['en'], available: ['en'] }),
  spellSetLanguages: () => Promise.resolve({ active: ['en'], available: ['en'] }),

  saveTemplate: async (defaultName, data) =>
    await saveBytes(defaultName.endsWith('.dotx') ? defaultName : `${defaultName}.dotx`, data, {
      description: 'Word Template',
      accept: {
        'application/vnd.openxmlformats-officedocument.wordprocessingml.template': ['.dotx'],
      },
    }),
  openTemplate: async () => {
    const picked = await pickFile({ [DOCX_MIME]: ['.docx'] })
    if (!picked.length) return null
    const result = await openPickedDocx(picked[0])
    if (result === null) return null
    if ('needsPassword' in result) return { ...result, template: true }
    // a template opens as an UNTITLED document: the tab's seat holds the fresh
    // document (pathless), not the template file the picker named
    if ('bytes' in result && result.bytes) void putDraft(result.name, result.bytes)
    return { ...result, template: true, path: '' }
  },
  openDocxDecrypt: () =>
    Promise.resolve({
      ok: false as const,
      reason: 'unsupported' as const,
      error: 'Encrypted documents need the desktop app',
    }),
  openTemplateDecrypt: () =>
    Promise.resolve({
      ok: false as const,
      reason: 'unsupported' as const,
      error: 'Encrypted templates need the desktop app',
    }),
  listTemplates: () => Promise.resolve([]),
  listThemes: () =>
    Promise.resolve(
      Object.entries(store.get<Record<string, string>>('themes', {})).map(([name, xml]) => ({
        name,
        xml,
      })),
    ),
  saveTheme: async (defaultName, themeXml) => {
    const name = defaultName.endsWith('.xml') ? defaultName : `${defaultName}.xml`
    const themes = store.get<Record<string, string>>('themes', {})
    themes[name] = themeXml
    store.set('themes', themes)
    return { ok: true, path: name }
  },
  deleteTheme: (name) => {
    const themes = store.get<Record<string, string>>('themes', {})
    delete themes[name]
    store.set('themes', themes)
    return Promise.resolve(true)
  },
  pickTheme: async () => {
    const picked = await pickFile({ 'text/xml': ['.xml'], [DOCX_MIME]: ['.docx'] })
    if (!picked.length) return null
    const { file } = picked[0]
    if (file.name.toLowerCase().endsWith('.xml')) {
      return { name: file.name, xml: await file.text() }
    }
    // extract the theme part straight out of the docx zip
    try {
      const JSZip = (await import('jszip')).default
      const zip = await JSZip.loadAsync(await file.arrayBuffer())
      const xml = await zip.file('word/theme/theme1.xml')?.async('string')
      return { name: file.name, xml: xml ?? null }
    } catch {
      return { name: file.name, xml: null }
    }
  },

  saveDocxAs: async (defaultName, data) => {
    // the user's own hand: the picker is the point. A save that landed is a
    // state like any other — the tab's seat follows the file, so the next
    // restart puts the tab back on the document it now lives in
    const result = await saveBytes(defaultName, data)
    if (result.ok && result.path) void putDraft(result.path, data, result.path)
    return result
  },
  saveDocxNew: async (defaultName, data, auto) => {
    // the desktop's saveDocxNew writes silently into the default folder; the
    // browser has no default folder, and its only disk was the picker dialog —
    // which is how an AUTOSAVE of a never-saved document (the AI run's own
    // silent save, the draft tick) kept popping Save As under the user's
    // hands. An autosave now parks the bytes in the draft store and reports
    // success: the document marks itself saved, the draft store IS its disk,
    // and the next launch puts it back. An explicit save keeps the picker.
    if (auto) {
      const stored = await putDraft(defaultName, data)
      return stored
        ? { ok: true as const }
        : { ok: false as const, error: 'the draft store refused the autosave' }
    }
    const result = await saveBytes(defaultName, data)
    if (result.ok && result.path) void putDraft(result.path, data, result.path)
    return result
  },
  saveDocxTo: () => Promise.resolve({ ok: false, error: 'MCP save needs the desktop app' }),
  onMcpCommand: () => () => {},
  reportMcpResult: () => {},
  signalMcpReady: () => {},

  // draft-store capability: the App runs the autosave tick for a never-saved
  // document only where a draft store exists (the web build). The desktop has
  // its default folder; both optional members answer undefined there.
  draftSupported: () => true,
  clearDraft: () => clearDraft(),

  getRecentFiles: () => Promise.resolve(recent()),
  pickImage: async () => {
    const picked = await pickFile({
      'image/png': ['.png'],
      'image/jpeg': ['.jpg', '.jpeg'],
      'image/gif': ['.gif'],
    })
    if (!picked.length) return null
    const { file } = picked[0]
    const bytes = new Uint8Array(await file.arrayBuffer())
    const mime =
      file.type === 'image/png'
        ? 'image/png'
        : file.type === 'image/gif'
          ? 'image/gif'
          : 'image/jpeg'
    return { base64: bytesToBase64(bytes), mime, name: file.name, path: file.name, url: file.name }
  },
  pickDocx: async () => {
    const picked = await pickFile({ [DOCX_MIME]: ['.docx'] })
    if (!picked.length) return null
    const { file, handle } = picked[0]
    await idbPut(`handle:${file.name}`, handle)
    if (handle) pushRecent(file.name)
    return { name: file.name, path: file.name, dataUrl: URL.createObjectURL(file) }
  },
  pickLinkFile: () => Promise.resolve(null),
  readLinkSource: () => Promise.resolve({ ok: false as const, reason: 'unsupported' as const }),
  openLinkSource: () => Promise.resolve(false),
  offerLinkSource: () => {},
  claimLinkSource: () => Promise.resolve(null),
  onLinkSourceMark: () => () => {},
  linkSourceMarked: () => {},

  organizerOpen: () => Promise.resolve(null),
  organizerSave: () => Promise.resolve({ ok: false, error: 'needs the desktop app' }),
  openResultTab: () => Promise.resolve(),
  renameDoc: () => Promise.resolve({ ok: false as const, error: 'failed' as const }),
  moveDoc: () => Promise.resolve(null),
  fileInfo: async () => {
    if (!currentDocPath) return null
    const handle = await idbGet<FileSystemFileHandle>(`handle:${currentDocPath}`)
    if (!handle) return null
    const file = await handle.getFile()
    return {
      path: file.name,
      sizeBytes: file.size,
      createdMs: file.lastModified,
      modifiedMs: file.lastModified,
    }
  },
  pickMergeDataSource: async () => {
    const picked = await pickFile({ 'text/csv': ['.csv'] })
    if (!picked.length) return null
    const { file } = picked[0]
    let text = await file.text()
    if (text.charCodeAt(0) === 0xfeff) text = text.slice(1)
    const data = mergeDataFromRows(namedHeaders(parseCsv(text)))
    return {
      ok: true as const,
      source: {
        path: file.name,
        name: file.name,
        fields: [...data.fields],
        records: [...data.records] as Record<string, string>[],
      },
    }
  },
  writeMergeOutput: async (request) => {
    for (const file of request.files) {
      downloadBlob(new Blob([file.data], { type: DOCX_MIME }), file.name)
    }
    return { ok: true, count: request.files.length }
  },

  fontMetrics: () => Promise.resolve(null),
  fontAliases: () => Promise.resolve({}),

  getAiSettings: () => Promise.resolve(currentAiSettings()),
  setAiSettings: (settings) => {
    store.set('ai-settings', settings as unknown as Record<string, unknown>)
    aiSettingsChanged.emit(undefined)
    return Promise.resolve()
  },
  onAiSettingsChanged: (handler) => aiSettingsChanged.subscribe(() => handler()),
  openAiModelSettings: () => Promise.resolve(),
  openSkillsSettings: () => Promise.resolve(),

  print: () => {
    window.print()
    return Promise.resolve({ ok: true })
  },
  listPrinters: () => Promise.resolve([]),
  exportPdf: () => {
    // the print CSS produces the same pages; the browser's dialog offers "Save as PDF"
    window.print()
    return Promise.resolve({ ok: true })
  },
  exportHtml: (defaultName, html) => {
    downloadBlob(
      new Blob([html], { type: 'text/html' }),
      defaultName.endsWith('.html') ? defaultName : `${defaultName}.html`,
    )
    return Promise.resolve({ ok: true, path: defaultName })
  },
  exportMarkdown: (defaultName, markdown, images) => {
    const dropped = images.filter((img) => img.src.startsWith('genoffice-docx-media:')).length
    downloadBlob(
      new Blob([markdown], { type: 'text/markdown' }),
      defaultName.endsWith('.md') ? defaultName : `${defaultName}.md`,
    )
    return Promise.resolve({ ok: true, path: defaultName, imagesDropped: dropped })
  },
  printPdfBuffer: () =>
    Promise.resolve({ ok: false, error: 'PDF buffer export needs the desktop app' }),
  saveMergedPdf: () => Promise.resolve({ ok: false, error: 'PDF merge needs the desktop app' }),
  pickExportImagesTarget: () => Promise.resolve(null),
  takeExportPdf: () => Promise.resolve({ ok: false, error: 'needs the desktop app' }),
  writeExportImage: () => Promise.resolve({ ok: false, error: 'needs the desktop app' }),
  saveImageAs: async (src) => {
    try {
      const blob = await (await fetch(src)).blob()
      downloadBlob(blob, 'image.png')
      return { ok: true }
    } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : String(err) }
    }
  },
  onViewImage: () => () => {},

  aiChat: async (request) => {
    try {
      const settings = resolveAiSettings(request.settings, defaultAiSettings())
      const resolved = await bridgeConfig(settings)
      if ('error' in resolved) return { ok: false, error: resolved.error }
      const reply = await chatForProvider('custom', resolved.config, request.system, request.user)
      return { ok: true, content: reply.content }
    } catch (err) {
      return { ok: false, error: err instanceof Error ? err.message : String(err) }
    }
  },
  aiStream: (request) => {
    void runAiStream(request, (chunk) => streamChunks.emit(chunk))
    return Promise.resolve()
  },
  aiStreamCancel: (requestId) => {
    activeStreams.get(requestId)?.abort()
    return Promise.resolve()
  },
  aiGskStatus: (_withEmail?: boolean): Promise<GenSparkAccountStatus> =>
    Promise.resolve({ loggedIn: false }),
  aiGskLogin: () => Promise.resolve(),
  onGskLoginLanded: () => () => {},
  webSearch: () =>
    Promise.resolve({
      results: [],
      method: 'error',
      error: 'Web search needs the desktop app (the Word launcher)',
    }),
  imageSearch: () =>
    Promise.resolve({
      images: [],
      method: 'error',
      error: 'Image search needs the desktop app (the Word launcher)',
    }),
  analyzeMedia: () => Promise.resolve({ error: 'Media analysis needs the desktop app' }),
  fetchImage: async (url) => {
    try {
      const resp = await fetch(url)
      if (!resp.ok) return null
      const type = resp.headers.get('content-type') ?? ''
      const mime = type.includes('png')
        ? 'image/png'
        : type.includes('gif')
          ? 'image/gif'
          : 'image/jpeg'
      const bytes = new Uint8Array(await resp.arrayBuffer())
      return { base64: bytesToBase64(bytes), mime }
    } catch {
      return null
    }
  },
  aiGenerateImage: () =>
    Promise.resolve({ error: 'Image generation needs a media provider in the desktop app' }),

  pickAttachments: async () => {
    const picked = await pickFile(
      {
        'image/*': ATTACH_IMAGE_EXTS.size ? ['.png', '.jpg', '.jpeg', '.gif', '.webp'] : [],
        'text/plain': ['.txt', '.md', '.csv', '.json'],
        [DOCX_MIME]: ['.docx'],
        'application/pdf': ['.pdf'],
      },
      true,
    )
    if (!picked.length) return null
    const accepted: { path: string; name: string; ext: string; sizeBytes: number }[] = []
    for (const { file } of picked) {
      const key = `webfile://${++webFileSeq}/${file.name}`
      webFiles.set(key, file)
      accepted.push({
        path: key,
        name: file.name,
        ext: file.name.split('.').pop()?.toLowerCase() ?? '',
        sizeBytes: file.size,
      })
    }
    return { accepted, rejected: [] }
  },
  addAttachmentPaths: (paths) => {
    const accepted: { path: string; name: string; ext: string; sizeBytes: number }[] = []
    const rejected: string[] = []
    for (const path of paths) {
      const file = webFiles.get(path)
      if (!file) rejected.push(path)
      else
        accepted.push({
          path,
          name: file.name,
          ext: file.name.split('.').pop()?.toLowerCase() ?? '',
          sizeBytes: file.size,
        })
    }
    return Promise.resolve({ accepted, rejected })
  },
  addPastedImage: (data, ext) => {
    const name = `pasted-image-${Date.now()}.${ext}`
    const key = `webfile://${++webFileSeq}/${name}`
    webFiles.set(key, new File([data], name))
    return Promise.resolve({
      accepted: [{ path: key, name, ext, sizeBytes: data.byteLength }],
      rejected: [],
    })
  },
  copyImageToClipboard: async (dataUrl) => {
    try {
      const blob = await (await fetch(dataUrl)).blob()
      await navigator.clipboard.write([new ClipboardItem({ [blob.type]: blob })])
      return true
    } catch {
      return false
    }
  },
  readAttachment: async (path, offset, maxChars) => {
    const file = webFiles.get(path)
    if (!file) return { ok: false, error: 'attachment is gone' }
    const ext = file.name.split('.').pop()?.toLowerCase() ?? ''
    if (!TEXT_ATTACH_EXTS.has(ext))
      return { ok: false, error: `${ext || 'this type'} needs the desktop app to read` }
    const text = await file.text()
    return {
      ok: true,
      name: file.name,
      totalChars: text.length,
      text: text.slice(offset, offset + maxChars),
      offset,
    }
  },
  readAttachmentImage: async (path) => {
    const file = webFiles.get(path)
    if (!file) return { ok: false, error: 'attachment is gone' }
    if (file.size > 5 * 1024 * 1024) return { ok: false, error: 'image too large (5MB cap)' }
    return {
      ok: true,
      base64: bytesToBase64(new Uint8Array(await file.arrayBuffer())),
      mime: file.type || 'image/png',
    }
  },
  kbList: () => Promise.resolve([]),
  kbSearch: () => Promise.resolve([]),
  kbRead: () => Promise.resolve({ text: '', totalChars: 0, offset: 0 }),

  getPathForFile: (file) => {
    const key = `webfile://${++webFileSeq}/${file.name}`
    webFiles.set(key, file)
    return key
  },
  openNewTab: () => {
    window.open(location.href, '_blank')
    return Promise.resolve()
  },
  openSourcePath: () => Promise.resolve(),
  listDocsTabs: () => Promise.resolve([{ id: 'self', title: document.title, focused: true }]),
  arrangeAllWindows: () => Promise.resolve(),
  gatherWindows: () => Promise.resolve(),
  detachedWindowCount: () => Promise.resolve(0),
  onDetachedWindowsChanged: () => () => {},
  focusDocsTab: () => Promise.resolve(),
  onAiStream: (handler) => streamChunks.subscribe(handler),
  onMenuCommand: () => () => {},
  onPastePlain: () => () => {},
  onCloseCheck: () => () => {},
  reportCloseCheck: (state) => {
    closeGuard.dirty = state?.dirty === true
    closeGuard.autoSave = state?.autoSave === true
  },
  onCloseSaveRequest: () => () => {},
  reportCloseSaveResult: () => {},
  reportCommandState: () => {},
  keyCatalog: () => Promise.resolve([]),
  getKeyOverrides: () =>
    Promise.resolve(store.get<KeyOverrides>('key-overrides', {} as KeyOverrides)),
  setKeyOverrides: (overrides) => {
    store.set('key-overrides', overrides as unknown as Record<string, unknown>)
    keyOverridesChanged.emit(overrides)
    return Promise.resolve(overrides)
  },
  onKeyOverridesChanged: (handler) =>
    keyOverridesChanged.subscribe((o) => handler(o as KeyOverrides)),
  skillsList: () => Promise.resolve([]),
  skillText: () => Promise.resolve(''),
  runCli: () => Promise.resolve({ ok: false, code: -1, stdout: '', stderr: '' }),
}

const aiNamingApi = {
  suggestFileName: async (input: { content: string }) => {
    try {
      const settings = currentAiSettings()
      const resolved = await bridgeConfig(settings)
      if ('error' in resolved) return { ok: false as const, error: resolved.error }
      const reply = await chatForProvider(
        'custom',
        resolved.config,
        'You suggest short file names for documents. Answer with a bare file name only, no extension, no quotes.',
        input.content.slice(0, 4000),
      )
      return {
        ok: true as const,
        name: reply.content
          ?.trim()
          .replace(/[\\/:*?"<>|]/g, '')
          .slice(0, 80),
      }
    } catch (err) {
      return { ok: false as const, error: err instanceof Error ? err.message : String(err) }
    }
  },
}

/**
 * The project chat store, web edition: the AI panel's conversation rides
 * localStorage under `wordweb.chat.<chatId>` (capped, oldest entries drop).
 * Unsaved documents bind their history to the TAB (`tab:<wtab>`), saved ones
 * to the file path — the same binding the desktop build derives from its
 * project folders. Closing the panel and reopening it (or the whole app)
 * continues the conversation it left, per document.
 */
const CHAT_KEY = (chatId: string) => `chat.${chatId}`
const CHAT_CAP = 200

function readChat(chatId: string): ChatMessage[] {
  return store.get<ChatMessage[]>(CHAT_KEY(chatId), [])
}

function writeChat(chatId: string, msgs: ChatMessage[]): void {
  store.set(CHAT_KEY(chatId), msgs.slice(-CHAT_CAP))
}

const projectApi = {
  resolveChat: async (args: { filePath: string | null; tempChatId?: string }) => ({
    projectId: 'web',
    chatId: args.filePath ? `file:${args.filePath}` : args.tempChatId || `tab:${wtabId()}`,
  }),
  appendChat: async (args: {
    chatId: string
    role: 'user' | 'assistant'
    text: string
    tools?: ChatMessage['tools']
    attachments?: ChatMessage['attachments']
    scope?: ChatMessage['scope']
  }) => {
    const msgs = readChat(args.chatId)
    const seq = (msgs[msgs.length - 1]?.seq ?? 0) + 1
    msgs.push({
      seq,
      ts: new Date().toISOString(),
      role: args.role,
      text: args.text,
      ...(args.tools ? { tools: args.tools } : {}),
      ...(args.attachments ? { attachments: args.attachments } : {}),
      ...(args.scope ? { scope: args.scope } : {}),
    })
    writeChat(args.chatId, msgs)
  },
  loadChat: async (args: { chatId: string; limit?: number }) =>
    readChat(args.chatId).slice(-(args.limit ?? CHAT_CAP)),
  rebindChat: async (args: { tempChatId: string; newChatId?: string; newFilePath?: string }) => {
    const target = args.newChatId ?? (args.newFilePath ? `file:${args.newFilePath}` : null)
    if (!target || target === args.tempChatId) {
      return { projectId: 'web', chatId: target ?? args.tempChatId }
    }
    const msgs = readChat(args.tempChatId)
    if (msgs.length > 0) writeChat(target, [...readChat(target), ...msgs])
    store.set(CHAT_KEY(args.tempChatId), [])
    return { projectId: 'web', chatId: target }
  },
  listChats: () => Promise.resolve([]),
  deleteChat: async (args: { chatId: string }) => {
    store.set(CHAT_KEY(args.chatId), [])
  },
}

/** install when no preload bridge is present (plain browser) */
export function installWebShim(): void {
  if (typeof window === 'undefined') return
  if ('desktop' in window && (window as any).desktop) return
  ;(window as any).desktop = api
  ;(window as any).aiNamingApi = aiNamingApi
  ;(window as any).projectApi = projectApi
  ;(window as any).__wordWebShim = true
  installCloseGuard()
  // the caret comes back with the window, the viewport rides the seat
  installFocusRestore()
  installViewportCapture()
}

installWebShim()
