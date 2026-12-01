import { readFile } from 'node:fs/promises'
import { basename, extname } from 'node:path'
import { mergeDataFromRows, type MergeRecord } from '@genoffice/docx-engine'

/**
 * The data source of a mail merge: the local CSV file the records come from.
 * The file is read here, in the main process, because that is where the file
 * system is; the renderer only ever sees the records.
 *
 * The record shape belongs to the docx engine, so a list produced by the same
 * engine parses identically here.
 */

/** A data source the mail merge reads: the field names and the records. */
export interface MergeDataSource {
  /** absolute path of the file the records came from */
  path: string
  /** the file's name, for the UI */
  name: string
  /** the column names, in file order */
  fields: string[]
  /** one entry per record */
  records: MergeRecord[]
}

/** the file extensions a data source may have */
export const MERGE_DATA_SOURCE_EXTENSIONS = ['csv'] as const

/**
 * BOM-aware CSV byte decode: a UTF-8 BOM is stripped, everything else decodes
 * as UTF-8.
 */
function decodeCsvBuffer(bytes: Buffer): string {
  const bom = bytes[0] === 0xef && bytes[1] === 0xbb && bytes[2] === 0xbf
  return bytes.toString('utf8', bom ? 3 : 0)
}

/** RFC 4180 CSV rows: quoted fields may hold commas, quotes and line breaks. */
export function parseCsv(text: string): string[][] {
  const rows: string[][] = []
  let row: string[] = []
  let field = ''
  let inQuotes = false
  let i = 0
  const pushField = () => {
    row.push(field)
    field = ''
  }
  const pushRow = () => {
    pushField()
    rows.push(row)
    row = []
  }
  while (i < text.length) {
    const ch = text[i]
    if (inQuotes) {
      if (ch === '"') {
        if (text[i + 1] === '"') {
          field += '"'
          i += 2
          continue
        }
        inQuotes = false
        i += 1
        continue
      }
      field += ch
      i += 1
      continue
    }
    if (ch === '"' && field === '') {
      inQuotes = true
      i += 1
      continue
    }
    if (ch === ',') {
      pushField()
      i += 1
      continue
    }
    if (ch === '\r' || ch === '\n') {
      if (ch === '\r' && text[i + 1] === '\n') i += 1
      pushRow()
      i += 1
      continue
    }
    field += ch
    i += 1
  }
  // a trailing line break already closed the last row; otherwise flush it
  if (field !== '' || row.length > 0) pushRow()
  return rows
}

/**
 * Read a local .csv as a mail merge data source.
 *
 * The first row names the fields; the rows below it are the records.
 */
export async function readMergeDataSource(path: string): Promise<MergeDataSource> {
  const extension = extname(path).toLowerCase()
  if (extension !== '.csv') throw new Error(`unsupported data source: ${extension || path}`)
  const rows = parseCsv(decodeCsvBuffer(await readFile(path)))
  const data = mergeDataFromRows(namedHeaders(rows))
  return {
    path,
    name: basename(path),
    fields: [...data.fields],
    records: [...data.records],
  }
}

/**
 * A header cell that is empty names no field, and two cells with the same
 * name would fight over one value: the second becomes "Name2", the way Word
 * names them.
 */
function namedHeaders(rows: readonly (readonly string[])[]): readonly (readonly string[])[] {
  const header = rows[0]
  if (!header) return []
  const seen = new Map<string, number>()
  const names = header.map((raw, index) => {
    const name = raw.trim() || `Column${index + 1}`
    const count = seen.get(name) ?? 0
    seen.set(name, count + 1)
    return count === 0 ? name : `${name}${count + 1}`
  })
  return [names, ...rows.slice(1)]
}
