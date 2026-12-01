/** Browser stub for `node:child_process` (spawning is impossible in a browser) */
export function spawn(): never {
  throw new Error('child_process is not available in the browser build')
}
export function spawnSync(): never {
  throw new Error('child_process is not available in the browser build')
}
export function exec(): never {
  throw new Error('child_process is not available in the browser build')
}
export function execSync(): never {
  throw new Error('child_process is not available in the browser build')
}
export default { spawn, spawnSync, exec, execSync }
