import {
  fixedProviderConfig,
  type AiProviderId,
  type AiSettings,
} from '@genoffice/ai-provider/browser'

export interface AiModelPickerGroup {
  readonly id: AiProviderId
  /** set on custom groups: one group per saved endpoint */
  readonly endpoint?: string | undefined
  readonly label: string
  readonly models: readonly string[]
}

export interface AiModelPickerSelection {
  readonly provider: AiProviderId
  readonly endpoint?: string | undefined
  readonly model: string
}

const FIXED_GROUP: AiModelPickerGroup = {
  id: 'custom',
  label: 'AI',
  models: [fixedProviderConfig().model],
}

/**
 * AI runs on one fixed backend (NVIDIA Nemotron — see the fixed config in
 * @genoffice/ai-provider), so the composer chip offers exactly one group
 * with exactly one model. The historical multi-vendor catalog is gone; the
 * `gskLoggedIn` argument is kept for call-site compatibility and ignored.
 */
export function aiModelPickerGroups(
  _input: AiSettings,
  _gskLoggedIn: boolean,
): AiModelPickerGroup[] {
  return [FIXED_GROUP]
}

/** The active pick always resolves to the fixed backend and its model. */
export function aiModelPickerSelection(input: AiSettings): AiModelPickerSelection {
  const model =
    input.providers?.custom?.model?.trim() || fixedProviderConfig().model || FIXED_GROUP.models[0]!
  return { provider: 'custom', model }
}

/**
 * Writes a selection back. The provider is always the fixed backend; a pick
 * of the fixed model (the only row the picker offers) changes nothing. Any
 * other model id still lands on the custom slot — a stray caller cannot
 * route AI anywhere else because the request path re-stamps the fixed config.
 */
export function withAiModelSelection(input: AiSettings, pick: AiModelPickerSelection): AiSettings {
  return {
    ...input,
    provider: 'custom',
    providers: { ...input.providers, custom: { ...fixedProviderConfig(), model: pick.model } },
  }
}
