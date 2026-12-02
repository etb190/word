import { describe, expect, it } from 'vitest'
import { defaultAiSettings, fixedProviderConfig } from '@genoffice/ai-provider'
import {
  aiModelPickerGroups,
  aiModelPickerSelection,
  withAiModelSelection,
} from '../src/ai-model-picker-options'

describe('aiModelPickerGroups', () => {
  it('offers exactly one group — the fixed AI backend', () => {
    expect(aiModelPickerGroups(defaultAiSettings(), false)).toEqual([
      { id: 'custom', label: 'AI', models: [fixedProviderConfig().model] },
    ])
  })

  it('the catalog never grows with stored providers or sign-in state', () => {
    const settings = defaultAiSettings()
    settings.providers.anthropic = { apiKey: 'k', model: 'claude-next' }
    settings.providers.codex = { apiKey: '', model: '', cliPath: '/usr/local/bin/codex' }
    expect(aiModelPickerGroups(settings, true)).toEqual([
      { id: 'custom', label: 'AI', models: [fixedProviderConfig().model] },
    ])
  })
})

describe('selection round trip', () => {
  it('always reads back the fixed provider and model', () => {
    expect(aiModelPickerSelection(defaultAiSettings())).toEqual({
      provider: 'custom',
      model: fixedProviderConfig().model,
    })
  })

  it('writes keep the fixed provider, whatever a caller asks for', () => {
    const next = withAiModelSelection(defaultAiSettings(), {
      provider: 'anthropic',
      model: 'claude-next',
    })
    expect(next.provider).toBe('custom')
    expect(next.providers.custom.model).toBe('claude-next')
    expect(next.providers.custom.baseUrl).toBe(fixedProviderConfig().baseUrl)
    expect(aiModelPickerSelection(next)).toEqual({
      provider: 'custom',
      model: 'claude-next',
    })
  })
})
