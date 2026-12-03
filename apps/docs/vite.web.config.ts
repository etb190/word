import { resolve } from 'node:path'
import react from '@vitejs/plugin-react'
import { defineConfig, type Plugin } from 'vite'

// Web (browser) build of the docs renderer: the bundle GitHub Pages serves and
// the <1MB Word.exe launcher opens. Same renderer sources as the Electron app;
// apps/docs/src/renderer/web-shim.ts provides the bridge when no preload exists.

// Resolve workspace packages from this checkout's sources (same aliases as the
// electron build so both bundles see identical code).
const stubs = (name: string) => resolve(__dirname, 'src/renderer/web-node-stubs', name)
const localAlias: Record<string, string> = {
  '@genoffice/docx-engine/lazy-media': resolve(
    __dirname,
    '../../packages/docx-engine/src/lazy-media.ts',
  ),
  '@genoffice/docx-engine/zip-splice': resolve(
    __dirname,
    '../../packages/docx-engine/src/zip-splice.ts',
  ),
  '@genoffice/docx-engine': resolve(__dirname, '../../packages/docx-engine/src/index.ts'),
  // node builtins reached only through dead main-process branches: inert stubs
  'node:fs/promises': stubs('node-fs-promises.ts'),
  'node:fs': stubs('node-fs.ts'),
  'node:os': stubs('node-os.ts'),
  'node:path': stubs('node-path.ts'),
  'node:string_decoder': stubs('node-string-decoder.ts'),
  'node:child_process': stubs('node-child-process.ts'),
  'node:crypto': stubs('node-crypto.ts'),
}

/** the Electron CSP blocks remote origins; the web build needs https for AI
 *  providers plus loopback http for Word.exe's local AI bridge (127.0.0.1) */
function relaxCspForWeb(): Plugin {
  return {
    name: 'relax-csp-for-web',
    transformIndexHtml(html) {
      return html.replace(
        /content="([^"]*)"/,
        (_m, csp: string) =>
          `content="${csp
            .replace("script-src 'self'", "script-src 'self' 'wasm-unsafe-eval'")
            .replace("img-src 'self' data: blob:", "img-src 'self' data: blob: https:")
            .replace(
              "connect-src 'self'",
              // blob: too — opening a document hands the picked file over as a
              // one-shot blob: URL (web-shim openPickedDocx), and fetch() of it
              // dies with "TypeError: Failed to fetch" when connect-src omits
              // the scheme (the CSP block surfaces as a plain network error)
              "connect-src 'self' blob: https: wss: http://127.0.0.1:* http://localhost:*",
            )
            .replace("font-src 'self' data: blob:", "font-src 'self' data: blob: https:")}"`,
      )
    },
  }
}

export default defineConfig({
  root: 'src/renderer',
  base: './',
  plugins: [react(), relaxCspForWeb()],
  resolve: { alias: localAlias },
  build: {
    outDir: resolve(__dirname, 'dist-web'),
    emptyOutDir: true,
    target: 'es2022',
    // a Word clone legitimately ships big engines; raise the warning floor
    chunkSizeWarningLimit: 4000,
  },
})
