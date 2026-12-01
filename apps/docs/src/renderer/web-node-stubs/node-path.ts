/** Browser stub for `node:path` (posix-only joins) */
export const sep = '/'
export const delimiter = ':'
export function join(...parts: string[]): string {
  return parts.filter((p) => p !== '' && p !== undefined && p !== null).join(sep)
}
export function dirname(p: string): string {
  const i = p.lastIndexOf(sep)
  return i <= 0 ? '.' : p.slice(0, i)
}
export function basename(p: string): string {
  return p.slice(p.lastIndexOf(sep) + 1)
}
export function isAbsolute(p: string): boolean {
  return p.startsWith(sep)
}
export function resolve(...parts: string[]): string {
  return join(...parts)
}
export default { sep, delimiter, join, dirname, basename, isAbsolute, resolve }
