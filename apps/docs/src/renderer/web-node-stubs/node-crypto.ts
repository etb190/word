/** Browser stub for `node:crypto` — Web Crypto covers the real needs */
export function createHash(algorithm: string): any {
  throw new Error(`node:crypto createHash(${algorithm}) is not available in the browser build`)
}
export function randomUUID(): string {
  return crypto.randomUUID()
}
export default { createHash, randomUUID }
