/**
 * Browser stub for `node:fs/promises` — every binding throws if a dead
 * main-process branch ever reaches it (the Codex app-server path).
 */
async function unavailable(fn: string): Promise<never> {
  throw new Error(`${fn} is not available in the browser build`)
}
export const readFile = (...a: unknown[]) => unavailable(`readFile(${a.length} args)`)
export const writeFile = (...a: unknown[]) => unavailable('writeFile')
export const mkdir = (...a: unknown[]) => unavailable('mkdir')
export const stat = (...a: unknown[]) => unavailable('stat')
export const lstat = (...a: unknown[]) => unavailable('lstat')
export const readdir = (...a: unknown[]) => unavailable('readdir')
export const access = (...a: unknown[]) => unavailable('access')
export const mkdtemp = (...a: unknown[]) => unavailable('mkdtemp')
export const unlink = (...a: unknown[]) => unavailable('unlink')
export const rename = (...a: unknown[]) => unavailable('rename')
export const rm = (...a: unknown[]) => unavailable('rm')
export const copyFile = (...a: unknown[]) => unavailable('copyFile')
export const open = (...a: unknown[]) => unavailable('open')
export default { readFile, writeFile, mkdir, stat, lstat, readdir, access, mkdtemp, unlink, rename, rm, copyFile, open }
