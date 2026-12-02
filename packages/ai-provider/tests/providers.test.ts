import { describe, expect, it } from 'vitest'
import {
  AI_PROVIDERS,
  DEFAULT_MAX_OUTPUT_TOKENS,
  FIXED_AI_API_KEY,
  FIXED_AI_BASE_URL,
  FIXED_AI_MODEL,
  MAX_MAX_OUTPUT_TOKENS,
  MIN_MAX_OUTPUT_TOKENS,
  activeProvider,
  clampMaxOutputTokens,
  cloudToolsEnabled,
  defaultAiSettings,
  fixedProviderConfig,
  maxOutputTokensOf,
  resolveAiSettings,
} from '../src/providers'
import type { AiProviderId } from '../src/types'

describe('defaultAiSettings', () => {
  it('gives every provider its default model and an empty key, with the fixed backend active', () => {
    const settings = defaultAiSettings()
    expect(settings.provider).toBe('custom')
    for (const meta of AI_PROVIDERS) {
      if (meta.id === 'custom') continue // the fixed slot carries the built-in backend
      expect(settings.providers[meta.id].apiKey).toBe('')
      expect(settings.providers[meta.id].model).toBe(meta.defaultModel)
    }
    expect(settings.providers.custom).toEqual(fixedProviderConfig())
    expect(settings.providers.custom.apiKey).toBe(FIXED_AI_API_KEY)
    expect(settings.providers.custom.model).toBe(FIXED_AI_MODEL)
    expect(settings.providers.custom.baseUrl).toBe(FIXED_AI_BASE_URL)
    expect(settings.providers.codex.cliPath).toBe('')
    expect(settings.providers.codex.model).toBe('')
    expect(settings.providers.anthropic.baseUrl).toBeUndefined()
  })

  it('applies caller-supplied default keys only to the listed providers', () => {
    const settings = defaultAiSettings({ anthropic: 'sk-ant-preset' })
    expect(settings.providers.anthropic.apiKey).toBe('sk-ant-preset')
    expect(settings.providers.gemini.apiKey).toBe('')
  })
})

describe('provider model catalog', () => {
  it("offers the vendor's own DeepSeek ids, not the Genspark pool spelling", () => {
    const genspark = AI_PROVIDERS.find((provider) => provider.id === 'genspark')!
    const deepseek = AI_PROVIDERS.find((provider) => provider.id === 'deepseek')!

    expect(deepseek.models).toContain('deepseek-flash')
    expect(deepseek.models).not.toContain('deep-seek-v4.1-flash')
    expect(deepseek.models).not.toContain('deepseek-v4-flash')
    expect(deepseek.models).not.toContain('deepseek-v4-flash-vision-exp')
    expect(genspark.models).not.toContain('deep-seek-v4-flash')
    expect(genspark.models).not.toContain('deep-seek-v4-flash-vision-exp-openrouter')
  })

  it('serves DeepSeek V4.1 Flash through the Genspark proxy under its hyphenated pool id', () => {
    const genspark = AI_PROVIDERS.find((provider) => provider.id === 'genspark')!
    expect(genspark.models).toContain('deep-seek-v4.1-flash')
    expect(genspark.models).not.toContain('deep-seek-v4-pro')
  })

  it('keeps Responses-only models out of the OpenCode tiers (no such protocol yet)', () => {
    for (const id of ['opencode-zen', 'opencode-go'] as const) {
      const meta = AI_PROVIDERS.find((provider) => provider.id === id)!
      expect(meta.models).toContain(meta.defaultModel)
      expect(meta.needsBaseUrl).toBeUndefined()
      for (const model of meta.models) {
        expect(model).not.toMatch(/^(gpt-|grok-|muse-spark-)/)
      }
    }
  })

  it('seeds Requesty with managed policy ids (short names, no vendor prefix)', () => {
    const requesty = AI_PROVIDERS.find((provider) => provider.id === 'requesty')!
    expect(requesty.models).toContain(requesty.defaultModel)
    expect(requesty.needsBaseUrl).toBeUndefined()
    for (const model of requesty.models) {
      expect(model).not.toContain('/')
    }
  })

  it('seeds Opper with pool ids (bare names, no vendor prefix)', () => {
    const opper = AI_PROVIDERS.find((provider) => provider.id === 'opper')!
    expect(opper.models).toContain(opper.defaultModel)
    expect(opper.needsBaseUrl).toBeUndefined()
    for (const model of opper.models) {
      expect(model).not.toContain('/')
    }
  })

  it('seeds Atlas Cloud with lab-namespaced model ids', () => {
    const atlas = AI_PROVIDERS.find((provider) => provider.id === 'atlascloud')!
    expect(atlas.models).toContain(atlas.defaultModel)
    expect(atlas.needsBaseUrl).toBeUndefined()
    for (const model of atlas.models) {
      expect(model).toMatch(/^[a-z0-9-]+\/[A-Za-z0-9._-]+$/)
    }
  })

  it('seeds Runcrate with lab-namespaced model ids', () => {
    const runcrate = AI_PROVIDERS.find((provider) => provider.id === 'runcrate')!
    expect(runcrate.models).toContain(runcrate.defaultModel)
    expect(runcrate.needsBaseUrl).toBeUndefined()
    for (const model of runcrate.models) {
      expect(model).toMatch(/^[A-Za-z0-9-]+\/[A-Za-z0-9._-]+$/)
    }
  })

  it('seeds CloudGPU with bare model ids (no vendor prefix)', () => {
    const cloudgpu = AI_PROVIDERS.find((provider) => provider.id === 'cloudgpu')!
    expect(cloudgpu.models).toEqual([
      'deepseek-v4.1-flash',
      'deepseek-v4-pro',
      'glm-5.3-flash',
      'kimi-k2.6',
      'minimax-m3',
    ])
    expect(cloudgpu.defaultModel).toBe('deepseek-v4.1-flash')
    expect(cloudgpu.models).toContain(cloudgpu.defaultModel)
    expect(cloudgpu.needsBaseUrl).toBeUndefined()
    expect(cloudgpu.keyPlaceholder).toBe('sk-...')
    for (const model of cloudgpu.models) {
      expect(model).not.toContain('/')
    }
  })

  it('seeds SiliconFlow with lab-namespaced ids and the CN endpoint base', () => {
    const siliconflow = AI_PROVIDERS.find((provider) => provider.id === 'siliconflow')!
    expect(siliconflow.models).toEqual([
      'deepseek-ai/DeepSeek-V4.1-Flash',
      'deepseek-ai/DeepSeek-V4-Pro',
      'deepseek-ai/DeepSeek-V3.2',
      'zai-org/GLM-5.3',
      'zai-org/GLM-5.3-Flash',
      'moonshotai/Kimi-K2.7-Code',
      'Qwen/Qwen3.8-27B',
    ])
    expect(siliconflow.defaultModel).toBe('deepseek-ai/DeepSeek-V4-Pro')
    expect(siliconflow.models).toContain(siliconflow.defaultModel)
    expect(siliconflow.needsBaseUrl).toBeUndefined()
    expect(siliconflow.keyPlaceholder).toBe('sk-...')
  })

  it('seeds PPIO with lowercase namespaced ids', () => {
    const ppio = AI_PROVIDERS.find((provider) => provider.id === 'ppio')!
    expect(ppio.models).toEqual([
      'deepseek/deepseek-v4.1-flash',
      'deepseek/deepseek-v4-pro',
      'moonshotai/kimi-k3',
      'zai-org/glm-5.3',
      'qwen/qwen3.8-max',
      'minimax/minimax-m3.1-flash',
    ])
    expect(ppio.defaultModel).toBe('deepseek/deepseek-v4.1-flash')
    expect(ppio.models).toContain(ppio.defaultModel)
    expect(ppio.needsBaseUrl).toBeUndefined()
    expect(ppio.keyPlaceholder).toBe('sk-...')
    for (const model of ppio.models) {
      expect(model).toBe(model.toLowerCase())
    }
  })

  it('seeds Command Code with vendor-prefixed ids and no Claude/GPT/Grok in the list', () => {
    const cc = AI_PROVIDERS.find((provider) => provider.id === 'commandcode')!
    expect(cc.label).toBe('Command Code')
    expect(cc.defaultModel).toBe('zai-org/GLM-5.3')
    expect(cc.models).toContain(cc.defaultModel)
    expect(cc.needsBaseUrl).toBeUndefined()
    for (const model of cc.models) {
      // the CLI model reference spells every listed open-weight / Gemini id lab-prefixed
      expect(model).toMatch(/^[A-Za-z0-9-]+\/[A-Za-z0-9._-]+$/)
      // Claude rides a different route; GPT/Grok need the Responses API for tools
      expect(model).not.toMatch(/(^|\/)(claude-|gpt-|grok-)/)
    }
  })

  it('seeds Cheaper Inference with bare model ids (no vendor prefix)', () => {
    const ci = AI_PROVIDERS.find((provider) => provider.id === 'cheaperinference')!
    expect(ci.models).toContain(ci.defaultModel)
    expect(ci.needsBaseUrl).toBeUndefined()
    for (const model of ci.models) {
      expect(model).not.toContain('/')
    }
  })

  it('seeds Kimi with the K3.1 flagship ahead of the still-sold K3', () => {
    const kimi = AI_PROVIDERS.find((provider) => provider.id === 'kimi')!
    expect(kimi.models).toEqual(['kimi-k3.1-pro', 'kimi-k3'])
    expect(kimi.defaultModel).toBe('kimi-k3.1-pro')
    expect(kimi.needsBaseUrl).toBeUndefined()
  })

  it('seeds Claude with Sonnet 5.5 as default and Gemini with 4 Argon ahead of 3.8 Flash', () => {
    const anthropic = AI_PROVIDERS.find((provider) => provider.id === 'anthropic')!
    expect(anthropic.models.slice(0, 2)).toEqual(['claude-opus-5-5', 'claude-sonnet-5-5'])
    expect(anthropic.defaultModel).toBe('claude-sonnet-5-5')
    expect(anthropic.models.indexOf('claude-fable-5-2')).toBe(2)
    expect(anthropic.models).toContain('claude-fable-5-1')
    const gemini = AI_PROVIDERS.find((provider) => provider.id === 'gemini')!
    expect(gemini.models.slice(0, 2)).toEqual(['gemini-4-argon', 'gemini-3.8-flash'])
    expect(gemini.defaultModel).toBe('gemini-3.8-flash')
  })
})

describe('resolveAiSettings', () => {
  it('returns fresh defaults when nothing is stored', () => {
    const defaults = defaultAiSettings({ anthropic: 'sk-ant-preset' })
    expect(resolveAiSettings({}, defaults)).toEqual(defaults)
  })

  it('falls back to defaults for null and non-object settings roots', () => {
    for (const stored of [null, 'settings', 7, true, []]) {
      const defaults = defaultAiSettings()
      expect(resolveAiSettings(stored, defaults)).toEqual(defaults)
    }
  })

  it('falls back to defaults for null and non-object provider maps', () => {
    for (const providers of [null, 'providers', 7, true, []]) {
      const defaults = defaultAiSettings()
      expect(resolveAiSettings({ providers } as never, defaults)).toEqual(defaults)
    }
  })

  it('ignores null and non-object provider entries', () => {
    for (const entry of [null, 'provider', 7, true, []]) {
      const defaults = defaultAiSettings()
      const resolved = resolveAiSettings(
        { provider: 'anthropic', providers: { anthropic: entry } } as never,
        defaults,
      )
      expect(resolved.providers.anthropic).toEqual(defaults.providers.anthropic)
      expect(activeProvider(resolved)).toBe('custom')
    }
  })

  it('stamps the fixed backend over the pre-provider single-endpoint shape', () => {
    const defaults = defaultAiSettings()
    const resolved = resolveAiSettings(
      { apiKey: 'legacy-key', model: 'legacy-model', baseUrl: 'https://legacy.example.com/v1' },
      defaults,
    )
    // the fixed backend wins over anything a legacy file carried
    expect(resolved.providers.custom).toEqual(fixedProviderConfig())
    // untouched providers keep their defaults
    expect(resolved.providers.anthropic).toEqual(defaults.providers.anthropic)
  })

  it('the fixed backend owns the custom slot regardless of the legacy base URL', () => {
    const resolved = resolveAiSettings({ apiKey: 'legacy-key' }, defaultAiSettings())
    expect(resolved.providers.custom.baseUrl).toBe(FIXED_AI_BASE_URL)
  })

  it('merges stored multi-provider settings over the defaults, provider by provider', () => {
    const defaults = defaultAiSettings({ anthropic: 'preset-key' })
    const resolved = resolveAiSettings(
      {
        provider: 'gemini',
        providers: {
          gemini: { apiKey: 'stored-gemini-key', model: 'gemini-2.5-pro' },
        } as never,
      },
      defaults,
    )
    // routing is fixed: the stored pick survives in its slot but never activates
    expect(resolved.provider).toBe('custom')
    expect(resolved.providers.gemini).toEqual({
      apiKey: 'stored-gemini-key',
      model: 'gemini-2.5-pro',
    })
    // provider not mentioned in stored.providers keeps the computed default
    expect(resolved.providers.anthropic.apiKey).toBe('preset-key')
  })

  it('rewrites a stored model id the vendor has retired', () => {
    const resolved = resolveAiSettings(
      {
        providers: {
          deepseek: { apiKey: 'sk-user', model: 'deepseek-reasoner' },
        } as never,
      },
      defaultAiSettings(),
    )
    expect(resolved.providers.deepseek).toEqual({
      apiKey: 'sk-user',
      model: 'deepseek-flash',
    })
  })

  it('rewrites retired DeepSeek ids and the old pool spelling to the listed id', () => {
    for (const model of [
      'deepseek-v4-flash',
      'deepseek-v4-flash-vision-exp',
      'deepseek-chat',
      'deepseek-reasoner',
      'deep-seek-v4.1-flash',
    ]) {
      const resolved = resolveAiSettings(
        { providers: { deepseek: { apiKey: 'sk-user', model } } as never },
        defaultAiSettings(),
      )
      expect(resolved.providers.deepseek.model).toBe('deepseek-flash')
    }
  })

  it('rewrites genspark model ids the proxy no longer serves', () => {
    const resolved = resolveAiSettings(
      {
        providers: {
          genspark: { apiKey: '', model: 'gemini-3.7-flash' },
        } as never,
      },
      defaultAiSettings(),
    )
    expect(resolved.providers.genspark.model).toBe('claude-opus-5-5')

    const gpt = resolveAiSettings(
      {
        providers: {
          genspark: { apiKey: '', model: 'gpt-5.6' },
        } as never,
      },
      defaultAiSettings(),
    )
    expect(gpt.providers.genspark.model).toBe('gpt-5.6-terra')

    const glm = resolveAiSettings(
      { providers: { glm: { apiKey: '', model: 'glm-5-turbo' } } as never },
      defaultAiSettings(),
    )
    expect(glm.providers.glm.model).toBe('glm-5.3-flash')
  })

  it('leaves a still-supported model id alone', () => {
    const resolved = resolveAiSettings(
      {
        providers: {
          deepseek: { apiKey: 'sk-user', model: 'deepseek-v4-pro' },
        } as never,
      },
      defaultAiSettings(),
    )
    expect(resolved.providers.deepseek.model).toBe('deepseek-v4-pro')
  })

  it('trims whitespace pasted around stored keys and base URLs', () => {
    const resolved = resolveAiSettings(
      {
        providers: {
          deepseek: { apiKey: ' sk-user\n', model: ' deepseek-v4-pro ' },
        } as never,
      },
      defaultAiSettings(),
    )
    expect(resolved.providers.deepseek.apiKey).toBe('sk-user')
    expect(resolved.providers.deepseek.model).toBe('deepseek-v4-pro')
    expect(resolved.providers.deepseek.baseUrl).toBeUndefined()
    // the fixed slot ignores stored values entirely
    expect(resolved.providers.custom).toEqual(fixedProviderConfig())
  })

  it('still remaps retired model ids padded with whitespace', () => {
    const resolved = resolveAiSettings(
      {
        providers: {
          deepseek: { apiKey: 'sk-user', model: ' deepseek-reasoner ' },
        } as never,
      },
      defaultAiSettings(),
    )
    expect(resolved.providers.deepseek.model).toBe('deepseek-flash')
  })

  it('stamps the fixed backend over a legacy single-endpoint file', () => {
    const resolved = resolveAiSettings(
      {
        apiKey: ' legacy-key ',
        model: ' legacy-model ',
        baseUrl: ' https://legacy.example.com/v1 ',
      },
      defaultAiSettings(),
    )
    expect(resolved.providers.custom).toEqual(fixedProviderConfig())
  })

  it('carries a stored output cap and clamps a hand-edited one', () => {
    // a multi-provider file (the legacy single-endpoint shape returns defaults wholesale)
    const stored = { providers: {} as never }
    expect(
      resolveAiSettings({ ...stored, maxOutputTokens: 32768 }, defaultAiSettings()).maxOutputTokens,
    ).toBe(32768)
    // a settings file edited by hand must not forward an absurd budget to the endpoint
    expect(
      resolveAiSettings({ ...stored, maxOutputTokens: 1 }, defaultAiSettings()).maxOutputTokens,
    ).toBe(MIN_MAX_OUTPUT_TOKENS)
    expect(
      resolveAiSettings({ ...stored, maxOutputTokens: 1e9 }, defaultAiSettings()).maxOutputTokens,
    ).toBe(MAX_MAX_OUTPUT_TOKENS)
    // absent stays absent: pre-existing settings files keep the default behaviour
    expect('maxOutputTokens' in resolveAiSettings(stored, defaultAiSettings())).toBe(false)
  })
})

describe('maxOutputTokensOf', () => {
  it('falls back to the default when the setting is absent or unusable', () => {
    expect(maxOutputTokensOf({})).toBe(DEFAULT_MAX_OUTPUT_TOKENS)
    expect(maxOutputTokensOf(undefined)).toBe(DEFAULT_MAX_OUTPUT_TOKENS)
    expect(maxOutputTokensOf({ maxOutputTokens: Number.NaN })).toBe(DEFAULT_MAX_OUTPUT_TOKENS)
    expect(maxOutputTokensOf({ maxOutputTokens: '8192' as unknown as number })).toBe(
      DEFAULT_MAX_OUTPUT_TOKENS,
    )
  })

  it('honors a stored cap inside the bounds', () => {
    expect(maxOutputTokensOf({ maxOutputTokens: 16384 })).toBe(16384)
    expect(maxOutputTokensOf({ maxOutputTokens: 3.7 })).toBe(MIN_MAX_OUTPUT_TOKENS)
    expect(maxOutputTokensOf({ maxOutputTokens: 20000 })).toBe(20000)
  })
})

describe('clampMaxOutputTokens', () => {
  it('floors, bounds and defaults whatever the settings field or the input box held', () => {
    expect(clampMaxOutputTokens(16384.9)).toBe(16384)
    expect(clampMaxOutputTokens(0)).toBe(MIN_MAX_OUTPUT_TOKENS)
    expect(clampMaxOutputTokens(5e6)).toBe(MAX_MAX_OUTPUT_TOKENS)
    expect(clampMaxOutputTokens(Number.POSITIVE_INFINITY)).toBe(DEFAULT_MAX_OUTPUT_TOKENS)
    expect(clampMaxOutputTokens(undefined)).toBe(DEFAULT_MAX_OUTPUT_TOKENS)
  })
})

describe('activeProvider', () => {
  it('always resolves to the fixed backend, whatever the settings file says', () => {
    expect(activeProvider(defaultAiSettings())).toBe('custom')

    const kimi = defaultAiSettings()
    kimi.provider = 'kimi'
    kimi.providers.kimi.apiKey = 'sk-user'
    expect(activeProvider(kimi)).toBe('custom')

    const unknown = defaultAiSettings()
    unknown.provider = 'nonsense' as AiProviderId
    expect(activeProvider(unknown)).toBe('custom')

    const genspark = defaultAiSettings()
    genspark.provider = 'genspark'
    expect(activeProvider(genspark)).toBe('custom')
  })
})

describe('gskToolsEnabled', () => {
  it('defaults on, survives resolveAiSettings, and only an explicit false turns it off', () => {
    expect(cloudToolsEnabled(defaultAiSettings())).toBe(true)
    // pre-toggle settings file (field absent) stays on
    const legacy = resolveAiSettings({ providers: {} as never }, defaultAiSettings())
    expect(cloudToolsEnabled(legacy)).toBe(true)
    const off = resolveAiSettings(
      { providers: {} as never, gskToolsEnabled: false },
      defaultAiSettings(),
    )
    expect(off.gskToolsEnabled).toBe(false)
    expect(cloudToolsEnabled(off)).toBe(false)
  })
})
