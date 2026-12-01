/** Browser stub for `node:string_decoder` (utf-8 incremental decoding) */
export class StringDecoder {
  private dec = new TextDecoder('utf-8')
  write(b: Uint8Array | ArrayBuffer): string {
    return this.dec.decode(b as ArrayBuffer, { stream: true })
  }
  end(b?: Uint8Array | ArrayBuffer): string {
    const tail = b ? this.dec.decode(b as ArrayBuffer, { stream: false }) : ''
    this.dec.decode(new Uint8Array(0))
    return tail
  }
}
export default { StringDecoder }
