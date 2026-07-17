import { describe, expect, it } from 'vitest'
import { decodeBase64 } from './base64'
import { crc32c, formatCrc32c } from './crc32c'
import {
  createDeterministicMockHistory,
} from './mockHistory'
import {
  calculateManifestCrc32c,
  formatChunkKey,
  isValidSessionKey,
  parseHistoryIndex,
  parseSessionChunk,
  parseSessionManifest,
} from './validation'

describe('historical Firebase validation', () => {
  it('validates session keys and deterministic chunk keys', () => {
    expect(isValidSessionKey('s_18446744073709551615')).toBe(true)
    expect(isValidSessionKey('s_-1')).toBe(false)
    expect(isValidSessionKey('session_1')).toBe(false)
    expect(formatChunkKey(0)).toBe('000000')
    expect(formatChunkKey(999_999)).toBe('999999')
    expect(() => formatChunkKey(1_000_000)).toThrow()
  })

  it('accepts valid index entries and isolates malformed entries', () => {
    const fixture = createDeterministicMockHistory()
    const parsed = parseHistoryIndex({
      s_42: fixture.manifest,
      invalid: { state: 'complete' },
    })
    expect(parsed.sessions).toHaveLength(1)
    expect(parsed.sessions[0].sessionId).toBe(42n)
    expect(parsed.malformedEntries).toHaveLength(1)
    expect(parsed.malformedEntries[0].sessionKey).toBe('invalid')
  })

  it('rejects malformed Firebase roots without unsafe fallback', () => {
    expect(() => parseHistoryIndex([])).toThrow(/must be an object/i)
    expect(() => parseHistoryIndex('complete')).toThrow(/must be an object/i)
  })

  it('validates a complete manifest including canonical CRC', () => {
    const fixture = createDeterministicMockHistory()
    const manifest = parseSessionManifest('s_42', fixture.manifest)
    expect(manifest.nextChunk).toBe(manifest.chunkCount)
    expect(manifest.uploadedRecords).toBe(manifest.retainedCount)
    expect(calculateManifestCrc32c(manifest)).toBe(manifest.manifestCrc32c)
  })

  it('rejects conflicting manifests', () => {
    const fixture = createDeterministicMockHistory()
    const wrongSession = { ...fixture.manifest, sessionId: '43' }
    expect(() => parseSessionManifest('s_42', wrongSession)).toThrow(
      /does not match/i,
    )
    const wrongProgress = { ...fixture.manifest, nextChunk: 0 }
    expect(() => parseSessionManifest('s_42', wrongProgress)).toThrow(
      /incomplete/i,
    )
    const wrongCrc = { ...fixture.manifest, manifestCrc32c: '00000000' }
    expect(() => parseSessionManifest('s_42', wrongCrc)).toThrow(/CRC32C/i)
  })

  it('validates final partial chunks and detects chunk corruption', () => {
    const fixture = createDeterministicMockHistory()
    const manifest = parseSessionManifest('s_42', fixture.manifest)
    const rawChunk = fixture.chunks.get('000000')
    const chunk = parseSessionChunk(rawChunk, manifest, 0)
    expect(chunk.meta.recordCount).toBe(3)
    const decoded = decodeBase64(chunk.payload)
    expect(formatCrc32c(crc32c(decoded))).toBe(chunk.meta.crc32c)
    decoded[10] ^= 1
    expect(formatCrc32c(crc32c(decoded))).not.toBe(chunk.meta.crc32c)
  })

  it('produces deterministic mock history', () => {
    const first = createDeterministicMockHistory()
    const second = createDeterministicMockHistory()
    expect(first.manifest).toEqual(second.manifest)
    expect(first.chunks.get('000000')).toEqual(second.chunks.get('000000'))
  })
})
