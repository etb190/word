declare module 'word-extractor' {
  interface WordExtractOptions {
    filterUnicode?: boolean
  }

  interface WordTextboxOptions extends WordExtractOptions {
    includeHeadersAndFooters?: boolean
    includeBody?: boolean
  }

  export interface ExtractedWordDocument {
    getBody(options?: WordExtractOptions): string
    getTextboxes(options?: WordTextboxOptions): string
  }

  export default class WordExtractor {
    extract(source: string | Buffer): Promise<ExtractedWordDocument>
  }
}
