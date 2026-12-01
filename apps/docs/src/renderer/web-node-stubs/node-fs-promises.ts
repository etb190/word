/**
 * Browser stub for `node:fs/promises` — every binding throws if a dead
 * main-process branch ever reaches it (the Codex app-server path).
 */
async function unavailable(fn: string): Promise<never> {
  throw new Error(`${fn} is not available in the browser build`)
}
export const readFile = (..._a: unknown[]) => unavailable('readFile')
export const writeFile = (..._a: unknown[]) => unavailable('writeFile')
export const mkdir = (..._a: unknown[]) => unavailable('mkdir')
export const stat = (..._a: unknown[]) => unavailable('stat')
export const lstat = (..._a: unknown[]) => unavailable('lstat')
export const readdir = (..._a: unknown[]) => unavailable('readdir')
export const access = (..._a: unknown[]) => unavailable('access')
export const mkdtemp = (..._a: unknown[]) => unavailable('mkdtemp')
export const unlink = (..._a: unknown[]) => unavailable('unlink')
export const rename = (..._a: unknown[]) => unavailable('rename')
export const rm = (..._a: unknown[]) => unavailable('rm')
export const copyFile = (..._a: unknown[]) => unavailable('copyFile')
export const open = (..._a: unknown[]) => unavailable('open')
export default {
  readFile,
  writeFile,
  mkdir,
  stat,
  lstat,
  readdir,
  access,
  mkdtemp,
  unlink,
  rename,
  rm,
  copyFile,
  open,
}
