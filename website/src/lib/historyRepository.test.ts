import { describe, expect, it } from 'vitest'
import { COMPLETED_HISTORY_QUERY } from './historyRepository'

describe('Firebase history repository policy', () => {
  it('uses the required completed-state sessionIndex query', () => {
    expect(COMPLETED_HISTORY_QUERY).toEqual({
      orderByChild: 'state',
      equalTo: 'complete',
    })
  })
})
