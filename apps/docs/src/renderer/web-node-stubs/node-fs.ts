/**
 * Browser stub for `node:fs` — the web renderer bundle only reaches fs through
 * ai-settings-guard's cliPath existence probe, which must simply fail closed.
 */
export function statSync(): { isFile(): boolean; isDirectory(): boolean; size: number; mtimeMs: number } {
  return { isFile: () => false, isDirectory: () => false, size: 0, mtimeMs: 0 }
}
export function existsSync(): boolean {
  return false
}
export default { statSync, existsSync }
