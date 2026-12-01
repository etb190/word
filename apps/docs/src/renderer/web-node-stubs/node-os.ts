/** Browser stub for `node:os` */
export function homedir(): string {
  return '/'
}
export function platform(): string {
  return 'browser'
}
export function tmpdir(): string {
  return '/tmp'
}
export default { homedir, platform, tmpdir }
