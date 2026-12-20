<script setup lang="ts">
import { ref, onMounted, computed, watch } from 'vue';
import { useRouter } from 'vue-router';
import { useI18n } from 'vue-i18n';
import { apiGet, apiRequest } from '../lib/api';

const { t } = useI18n();
const router = useRouter();

function goToWizard() { router.push('/wizard'); }

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

interface ToolDef {
  name: string;
  description: string;
  parameters?: Array<{
    name: string;
    type: string;
    description: string;
    required?: boolean;
    default?: unknown;
  }>;
  config_parameters?: Array<{
    name: string;
    type: string;
    description: string;
    required?: boolean;
    default?: unknown;
  }>;
}

interface AgentModelConfig {
  provider: string;
  model_id: string;
}

interface AgentReasoningConfig {
  enabled: boolean;
  effort: string;
}

// #295: the Active-mode settings PATCHed under the agent's "active" key.
interface AgentActiveConfig {
  enabled: boolean;
  model: string;
  cooldown_ms: number;
  mission_text: string;
  max_steps: number;
  daily_step_budget: number;
  max_completion_tokens: number;
}

interface Agent {
  id: string;
  name: string;
  description: string;
  identity: string;
  avatar: string;
  model: AgentModelConfig;
  temperature: number;
  reasoning: AgentReasoningConfig;
  budget: {
    max_chain_steps: number;
    max_tool_calls_per_chain: number;
    timeout_seconds: number;
    episodic_token_budget: number;
    semantic_token_budget: number;
    perspectives_token_budget: number;
  memory_file_token_budget: number;
  ambient_context_limit: number;
  session_report_token_budget: number;
    max_tool_result_chars: number;
    consolidation_tool_budget: number;
  };
  max_turn_age_days: number;
  enabled_tools: string[];
  allowed_nodes?: string[];
  tool_configs?: Record<string, unknown>;
  default_vision_model?: string;
  intake_interval?: string;
  intake_prompt?: string;
  created_at_unix_ms: number;
  updated_at_unix_ms: number;
  pad_context: boolean;
  context_window: number;
  active?: AgentActiveConfig;
}

interface ProviderInfo {
  provider_id: string;
  default_model: string;
}

interface ProvidersResponse {
  default_provider: string;
  providers: ProviderInfo[];
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

const agents = ref<Agent[]>([]);
const tools = ref<ToolDef[]>([]);
const providers = ref<ProviderInfo[]>([]);
const defaultProviderId = ref('');
const availableNodes = ref<string[]>([]);
const modelsForProvider = ref<string[]>([]);
const modelsLoading = ref(false);
const visionModels = ref<{provider_id: string; model_id: string; label: string}[]>([]);
const loading = ref(true);
const error = ref('');
const successMsg = ref('');
const showForm = ref(false);
const editingAgent = ref<Agent | null>(null);
const formTab = ref('identity');

const formData = ref({
  id: '',
  name: '',
  description: '',
  identity: '',
  avatar: '',
  model_provider: '',
  model_id: '',
  default_vision_model: '',
  temperature: 0.7,
  reasoning_enabled: false,
  reasoning_effort: 'high',
  pad_context: true,
  max_chain_steps: 200,
  max_tool_calls_per_chain: 10,
  timeout_seconds: 1800,
  context_window: 0,
  episodic_token_budget: 10000,
  semantic_token_budget: 10000,
  perspectives_token_budget: 3000,
  memory_file_token_budget: 2500,
  session_report_token_budget: 1500,
  ambient_context_limit: 5000,
  max_tool_result_chars: 75000,
  consolidation_tool_budget: 30,
  max_turn_age_days: 0,
  intake_interval: '',
  intake_prompt: '',
  intake_provider: '',
  intake_model: '',
  review_provider: '',
  review_model: '',
  session_report_provider: '',
  session_report_model: '',
  enabled_tools: [] as string[],
  allowed_nodes: [] as string[],
  tool_configs: {} as Record<string, unknown>,
  active_enabled: false,
  active_model: '',
  active_cooldown_ms: 3000,
  active_mission_text: '',
  active_max_steps: 20,
  active_daily_step_budget: 200,
  active_max_completion_tokens: 2000,
});

const isNew = computed(() => !editingAgent.value);

const providerOptions = computed(() =>
  providers.value.map((p) => ({ label: p.name || p.provider_id, value: p.provider_id }))
);

const intakeModelOptions = ref<string[]>([]);
const reviewModelOptions = ref<string[]>([]);
const sessionReportModelOptions = ref<string[]>([]);

const visionModelOptions = computed(() => [
  { label: 'None', value: '' },
  ...visionModels.value.map((m) => ({
    label: m.label,
    value: `${m.provider_id}/${m.model_id}`,
  })),
]);

interface FileToolConfig {
  restrict_to_workspace: boolean;
  workspace_root: string;
  path_allowlist: string[];
  path_denylist: string[];
}

function defaultFileToolConfig(): FileToolConfig {
  return {
    restrict_to_workspace: true,
    workspace_root: '',
    path_allowlist: [],
    path_denylist: []
  };
}

function ensureFileToolConfig(): FileToolConfig {
  const root = formData.value.tool_configs as Record<string, unknown>;
  const existing = root.file as Partial<FileToolConfig> | undefined;
  if (!existing || typeof existing !== 'object') {
    const created = defaultFileToolConfig();
    root.file = created;
    return created;
  }
  if (!Array.isArray(existing.path_allowlist)) existing.path_allowlist = [];
  if (!Array.isArray(existing.path_denylist)) existing.path_denylist = [];
  if (typeof existing.workspace_root !== 'string') existing.workspace_root = '';
  if (typeof existing.restrict_to_workspace !== 'boolean') existing.restrict_to_workspace = true;
  return existing as FileToolConfig;
}

const fileToolConfig = computed<FileToolConfig>(() => ensureFileToolConfig());

// Stored links / RSS feeds per-agent config (stored in tool_configs)
interface StoredLinkEntry { id: string; label: string; url: string; }
interface RssFeedEntry { id: string; label: string; url: string; }

function slugify(label: string): string {
  return label.toLowerCase().trim().replace(/[^a-z0-9]+/g, '-').replace(/^-+|-+$/g, '') || 'entry';
}

function ensureStoredLinksConfig(): StoredLinkEntry[] {
  const root = formData.value.tool_configs as Record<string, unknown>;
  const existing = root.stored_links as StoredLinkEntry[] | undefined;
  if (!existing || !Array.isArray(existing)) {
    const created: StoredLinkEntry[] = [];
    root.stored_links = created;
    return created;
  }
  return existing;
}
function ensureRssFeedsConfig(): RssFeedEntry[] {
  const root = formData.value.tool_configs as Record<string, unknown>;
  const existing = root.rss_feeds as RssFeedEntry[] | undefined;
  if (!existing || !Array.isArray(existing)) {
    const created: RssFeedEntry[] = [];
    root.rss_feeds = created;
    return created;
  }
  return existing;
}
const storedLinksConfig = computed<StoredLinkEntry[]>(() => ensureStoredLinksConfig());
const rssFeedsConfig = computed<RssFeedEntry[]>(() => ensureRssFeedsConfig());

function addStoredLink() { storedLinksConfig.value.push({ id: '', label: '', url: '' }); }
function removeStoredLink(i: number) { storedLinksConfig.value.splice(i, 1); }
function addRssFeed() { rssFeedsConfig.value.push({ id: '', label: '', url: '' }); }
function removeRssFeed(i: number) { rssFeedsConfig.value.splice(i, 1); }

// Auto-generate ID from label on label change
function onStoredLinkLabel(i: number) {
  storedLinksConfig.value[i].id = slugify(storedLinksConfig.value[i].label);
}
function onRssFeedLabel(i: number) {
  rssFeedsConfig.value[i].id = slugify(rssFeedsConfig.value[i].label);
}


// ---------------------------------------------------------------------------
// Data loading
// ---------------------------------------------------------------------------

async function loadAgents() {
  loading.value = true;
  error.value = '';
  try {
    const data = await apiGet<{ agents: Agent[] }>('/api/v1/agents');
    agents.value = data.agents;
  } catch (e: any) {
    error.value = e.message || t('agents.errors.loadFailed');
  } finally {
    loading.value = false;
  }
}

async function loadTools() {
  try {
    const data = await apiGet<{ tools: ToolDef[] }>('/api/v1/tools');
    tools.value = data.tools;
  } catch (_e: any) {
    // Non-critical — tool checkbox grid just won't show options
  }
}

async function loadProviders() {
  try {
    const data = await apiGet<ProvidersResponse>('/api/v1/providers');
    providers.value = Array.isArray(data.providers) ? data.providers : [];
    defaultProviderId.value = data.default_provider || '';
  } catch (_e: any) {
    providers.value = [];
    defaultProviderId.value = '';
  }
}

async function loadVisionModels() {
  try {
    const data = await apiGet<{ models?: {provider_id: string; model_id: string; label: string}[] }>('/api/v1/vision-models');
    visionModels.value = Array.isArray(data.models) ? data.models : [];
  } catch (_e: any) {
    visionModels.value = [];
  }
}

async function loadNodes() {
  try {
    const data = await apiGet<{ nodes: { name: string }[] }>('/api/v1/nodes');
    availableNodes.value = (data.nodes ?? []).map(n => n.name);
  } catch (_e: any) {
    availableNodes.value = [];
  }
}

async function loadModelsForProvider(providerId: string, keepModel = '') {
  modelsForProvider.value = [];
  if (!providerId) return;
  modelsLoading.value = true;
  try {
    const data = await apiGet<{ models?: string[] }>(`/api/v1/providers/${providerId}/models`);
    const models = Array.isArray(data.models) ? [...data.models].sort() : [];
    if (keepModel && keepModel.length > 0 && !models.includes(keepModel)) {
      models.unshift(keepModel);
    }
    modelsForProvider.value = models;
  } catch (_e: any) {
    if (keepModel) {
      modelsForProvider.value = [keepModel];
    }
  } finally {
    modelsLoading.value = false;
  }
}

// ---------------------------------------------------------------------------
// CRUD
// ---------------------------------------------------------------------------

function openCreate() {
  editingAgent.value = null;
  formTab.value = 'identity';
  formData.value = {
    id: '',
    name: '',
    description: '',
    identity: '',
    avatar: '',
    model_provider: defaultProviderId.value || providers.value[0]?.provider_id || '',
    model_id: '',
    default_vision_model: '',
    temperature: 0.7,
    reasoning_enabled: false,
    reasoning_effort: 'high',
    pad_context: true,
    max_chain_steps: 200,
    max_tool_calls_per_chain: 10,
    timeout_seconds: 1800,
    context_window: 0,
    episodic_token_budget: 10000,
    semantic_token_budget: 10000,
    perspectives_token_budget: 3000,
    memory_file_token_budget: 2500,
    session_report_token_budget: 1500,
    ambient_context_limit: 5000,
    max_tool_result_chars: 75000,
    consolidation_tool_budget: 30,
    max_turn_age_days: 0,
    intake_interval: '',
    intake_prompt: '',
    enabled_tools: [],
    allowed_nodes: [],
    tool_configs: {},
    active_enabled: false,
    active_model: '',
    active_cooldown_ms: 3000,
    active_mission_text: '',
    active_max_steps: 20,
    active_daily_step_budget: 200,
    active_max_completion_tokens: 2000,
  };
  const provider = providers.value.find((p) => p.provider_id === formData.value.model_provider);
  if (provider?.default_model) {
    formData.value.model_id = provider.default_model;
  }
  void loadModelsForProvider(formData.value.model_provider, formData.value.model_id);
  showForm.value = true;
}

function openEdit(a: Agent) {
  editingAgent.value = a;
  formTab.value = 'identity';
  formData.value = {
    id: a.id,
    name: a.name,
    description: a.description,
    identity: a.identity,
    avatar: a.avatar,
    model_provider: a.model?.provider || '',
    model_id: a.model?.model_id || '',
    default_vision_model: (a as any).default_vision_model || '',
    temperature: a.temperature,
    reasoning_enabled: a.reasoning?.enabled || false,
    reasoning_effort: a.reasoning?.effort || 'high',
    pad_context: a.pad_context ?? true,
    max_chain_steps: a.budget.max_chain_steps,
    max_tool_calls_per_chain: a.budget.max_tool_calls_per_chain,
    timeout_seconds: a.budget.timeout_seconds,
    context_window: a.context_window || 0,
    episodic_token_budget: a.budget.episodic_token_budget,
    semantic_token_budget: a.budget.semantic_token_budget,
    perspectives_token_budget: a.budget.perspectives_token_budget,
    memory_file_token_budget: a.budget.memory_file_token_budget,
    ambient_context_limit: a.budget.ambient_context_limit,
    session_report_token_budget: a.budget.session_report_token_budget,
    max_tool_result_chars: a.budget.max_tool_result_chars || 75000,
    consolidation_tool_budget: a.budget.consolidation_tool_budget,
    max_turn_age_days: (a as any).max_turn_age_days || 0,
    intake_interval: (a as any).intake_interval || '',
    intake_prompt: (a as any).intake_prompt || '',
    intake_provider: (a as any).intake_model_config?.provider || '',
    intake_model: (a as any).intake_model_config?.model || '',
    review_provider: (a as any).review_model_config?.provider || '',
    review_model: (a as any).review_model_config?.model || '',
    session_report_provider: (a as any).session_report_model_config?.provider || '',
    session_report_model: (a as any).session_report_model_config?.model || '',
    enabled_tools: [...a.enabled_tools],
    allowed_nodes: [...(a.allowed_nodes || [])],
    tool_configs: JSON.parse(JSON.stringify(a.tool_configs || {})),
    active_enabled: a.active?.enabled ?? false,
    active_model: a.active?.model || '',
    active_cooldown_ms: a.active?.cooldown_ms ?? 3000,
    active_mission_text: a.active?.mission_text || '',
    active_max_steps: a.active?.max_steps ?? 20,
    active_daily_step_budget: a.active?.daily_step_budget ?? 200,
    active_max_completion_tokens: a.active?.max_completion_tokens ?? 2000,
  };
  void loadModelsForProvider(formData.value.model_provider, formData.value.model_id);
  showForm.value = true;
}

function closeForm() {
  showForm.value = false;
  showActiveWarning.value = false;
  editingAgent.value = null;
}

// ---------------------------------------------------------------------------
// Active mode (#295): the switch warns before it goes on, and blank limits
// refuse to save (the server reads 0 as "no limit"; a blank is not a 0).
// ---------------------------------------------------------------------------

const showActiveWarning = ref(false);
const activeLimitsTouched = ref(false);

function isWholeNumber(v: unknown): boolean {
  return /^\d+$/.test(String(v ?? '').trim());
}

function activeLimitsValid(): boolean {
  const f = formData.value;
  return [
    f.active_cooldown_ms,
    f.active_max_steps,
    f.active_daily_step_budget,
    f.active_max_completion_tokens,
  ].every(isWholeNumber);
}

function activeLimitError(v: unknown): string {
  return activeLimitsTouched.value && !isWholeNumber(v)
    ? t('agents.errors.activeLimits')
    : '';
}

// The switch is controlled: enabling opens the warning dialog and only
// confirmActiveEnable() turns the model on (design: warn before it runs).
function onActiveEnabledInput(v: boolean | null) {
  if (v === true) {
    showActiveWarning.value = true;
  } else {
    formData.value.active_enabled = false;
  }
}

function confirmActiveEnable() {
  showActiveWarning.value = false;
  activeLimitsTouched.value = true;
  if (!activeLimitsValid()) {
    formTab.value = 'active';
    return;
  }
  formData.value.active_enabled = true;
}

function cancelActiveEnable() {
  showActiveWarning.value = false;
}

async function submitForm() {
  try {
    if (!formData.value.model_provider || !formData.value.model_id) {
      error.value = t('agents.errors.providerModelRequired');
      return;
    }

    activeLimitsTouched.value = true;
    if (!activeLimitsValid()) {
      formTab.value = 'active';
      return;
    }

    const payload: Record<string, unknown> = {
      name: formData.value.name,
      description: formData.value.description,
      identity: formData.value.identity,
      avatar: formData.value.avatar,
      model: {
        provider: formData.value.model_provider,
        model_id: formData.value.model_id,
      },
      temperature: Number(formData.value.temperature),
      reasoning: {
        enabled: formData.value.reasoning_enabled,
        effort: formData.value.reasoning_effort,
      },
      pad_context: formData.value.pad_context,
      context_window: Number(formData.value.context_window),
      budget: {
        max_chain_steps: Number(formData.value.max_chain_steps),
        max_tool_calls_per_chain: Number(formData.value.max_tool_calls_per_chain),
        timeout_seconds: Number(formData.value.timeout_seconds),
        episodic_token_budget: Number(formData.value.episodic_token_budget),
        semantic_token_budget: Number(formData.value.semantic_token_budget),
        perspectives_token_budget: Number(formData.value.perspectives_token_budget),
        memory_file_token_budget: Number(formData.value.memory_file_token_budget),
        ambient_context_limit: Number(formData.value.ambient_context_limit),
        session_report_token_budget: Number(formData.value.session_report_token_budget),
        max_tool_result_chars: Number(formData.value.max_tool_result_chars),
        consolidation_tool_budget: Number(formData.value.consolidation_tool_budget),
      },
      max_turn_age_days: Number(formData.value.max_turn_age_days),
      enabled_tools: formData.value.enabled_tools,
      allowed_nodes: formData.value.allowed_nodes,
      tool_configs: formData.value.tool_configs,
      default_vision_model: formData.value.default_vision_model || '',
      intake_interval: formData.value.intake_interval || '',
      intake_prompt: formData.value.intake_prompt || '',
      intake_provider: formData.value.intake_provider || '',
      intake_model: formData.value.intake_model || '',
      review_provider: formData.value.review_provider || '',
      review_model: formData.value.review_model || '',
      session_report_provider: formData.value.session_report_provider || '',
      session_report_model: formData.value.session_report_model || '',
      active: {
        enabled: formData.value.active_enabled,
        model: formData.value.active_model || '',
        cooldown_ms: Number(formData.value.active_cooldown_ms),
        mission_text: formData.value.active_mission_text,
        max_steps: Number(formData.value.active_max_steps),
        daily_step_budget: Number(formData.value.active_daily_step_budget),
        max_completion_tokens: Number(formData.value.active_max_completion_tokens),
      },
    };

    let savedId = formData.value.id;
    if (isNew.value) {
      const created = await apiRequest<Agent>('POST', '/api/v1/agents', payload);
      savedId = created.id || savedId;
    } else {
      await apiRequest('PATCH', `/api/v1/agents/${formData.value.id}`, payload);
    }
    closeForm();
    await loadAgents();
    successMsg.value = isNew.value
      ? t('agents.createSuccess', { id: savedId })
      : t('agents.updateSuccess', { id: savedId });
  } catch (e: any) {
    error.value = e.message;
  }
}

async function deleteAgent(id: string) {
  if (id === 'default') return;
  if (!confirm(t('agents.actions.confirmDelete', { id }))) return;
  try {
    await apiRequest('DELETE', `/api/v1/agents/${id}`);
    await loadAgents();
    successMsg.value = t('agents.deleteSuccess', { id });
  } catch (e: any) {
    error.value = e.message;
  }
}

// ---------------------------------------------------------------------------
// Export / Import
// ---------------------------------------------------------------------------

const exportLoading = ref<string>('');
const importInput = ref<HTMLInputElement | null>(null);
const importLoading = ref(false);

// Export dialog state
interface ExportFlags {
  ontology: boolean;
  schedules: boolean;
  gallivanting: boolean;
  gallivantingHistory: boolean;
  diary: boolean;
  sessions: boolean;
  reports: boolean;
  attachments: boolean;
  luaScripts: boolean;
  promptLogs: boolean;
  embeddings: boolean;
}

const defaultExportFlags = (): ExportFlags => ({
  ontology: true,
  schedules: true,
  gallivanting: true,
  gallivantingHistory: false,
  diary: true,
  sessions: false,
  reports: false,
  attachments: false,
  luaScripts: true,
  promptLogs: false,
  embeddings: true,
});

const showExportDialog = ref(false);
const exportTargetAgent = ref('');
const exportFlags = ref<ExportFlags>(defaultExportFlags());
const exportSessionOffset = ref<number>(0);
const exportSessionLimit = ref<number>(0);  // 0 = all

function openExportDialog(id: string) {
  exportTargetAgent.value = id;
  exportFlags.value = defaultExportFlags();
  exportSessionOffset.value = 0;
  exportSessionLimit.value = 0;
  showExportDialog.value = true;
}

async function confirmExport() {
  const id = exportTargetAgent.value;
  showExportDialog.value = false;
  exportLoading.value = id;
  try {
    const components: string[] = [];
    const f = exportFlags.value;
    if (f.ontology) components.push('ontology');
    if (f.schedules) components.push('schedules');
    if (f.gallivanting) components.push('gallivanting');
    if (f.gallivantingHistory) components.push('gallivanting_history');
    if (f.diary) components.push('diary');
    if (f.sessions) components.push('sessions');
    if (f.reports) components.push('reports');
    if (f.attachments) components.push('attachments');
    if (f.luaScripts) components.push('lua_scripts');
    if (f.promptLogs) components.push('prompt_logs');
    if (!f.embeddings) components.push('no_embeddings');

    const body: Record<string, any> = { components };
    if (f.sessions && exportSessionLimit.value > 0) {
      body.session_offset = exportSessionOffset.value;
      body.session_limit = exportSessionLimit.value;
    }

    const resp = await fetch(`/api/v1/agents/${id}/export`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
    });
    if (!resp.ok) {
      const errBody = await resp.text();
      throw new Error(errBody || `Export failed (${resp.status})`);
    }
    const blob = await resp.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = `${id}.agent`;
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    URL.revokeObjectURL(url);
    successMsg.value = `Exported agent "${id}" successfully.`;
  } catch (e: any) {
    error.value = e.message || 'Export failed';
  } finally {
    exportLoading.value = '';
  }
}

function triggerImport() {
  importInput.value?.click();
}

async function handleImport(event: Event) {
  const input = event.target as HTMLInputElement;
  const file = input.files?.[0];
  if (!file) return;

  importLoading.value = true;
  try {
    const resp = await fetch('/api/v1/agents/import?mode=merge', {
      method: 'POST',
      headers: { 'Content-Type': 'application/gzip' },
      body: file,
    });

    if (!resp.ok) {
      const errBody = await resp.text();
      throw new Error(errBody || `Import failed (${resp.status})`);
    }

    const result = await resp.json();
    successMsg.value = `Imported agent "${result.agent_id || file.name}" successfully.`;
    await loadAgents();
  } catch (e: any) {
    error.value = e.message || 'Import failed';
  } finally {
    importLoading.value = false;
    input.value = '';  // reset so same file can be selected again
  }
}

// ---------------------------------------------------------------------------
// Tool toggling
// ---------------------------------------------------------------------------

const selectedToolName = ref<string>('');

const sortedTools = computed(() =>
  [...tools.value].sort((a, b) => a.name.localeCompare(b.name))
);

const selectedTool = computed(() =>
  sortedTools.value.find(t => t.name === selectedToolName.value) || null
);

function isToolEnabled(toolName: string): boolean {
  return formData.value.enabled_tools.includes(toolName);
}

function toggleTool(toolName: string) {
  const idx = formData.value.enabled_tools.indexOf(toolName);
  if (idx >= 0) {
    formData.value.enabled_tools.splice(idx, 1);
  } else {
    formData.value.enabled_tools.push(toolName);
  }
}

function selectTool(toolName: string) {
  selectedToolName.value = toolName;
}

function enableAllTools() {
  formData.value.enabled_tools = tools.value.map(t => t.name);
}

function clearTools() {
  formData.value.enabled_tools = [];
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

function formatDate(unixMs: number): string {
  if (!unixMs) return '—';
  return new Date(unixMs).toLocaleString();
}

function toolCount(a: Agent): string {
  if (a.enabled_tools.length === 0) return t('agents.toolCountAll');
  return String(a.enabled_tools.length);
}

onMounted(() => {
  void Promise.all([loadAgents(), loadTools(), loadProviders(), loadNodes(), loadVisionModels()]);
});

watch(
  () => formData.value.model_provider,
  async (providerId, prevProviderId) => {
    if (!showForm.value || providerId === prevProviderId) return;
    const provider = providers.value.find((p) => p.provider_id === providerId);
    const keepModel = formData.value.model_id;
    if (!keepModel && provider?.default_model) {
      formData.value.model_id = provider.default_model;
    }
    await loadModelsForProvider(providerId, formData.value.model_id);
    if (
      formData.value.model_id &&
      modelsForProvider.value.length > 0 &&
      !modelsForProvider.value.includes(formData.value.model_id)
    ) {
      formData.value.model_id = provider?.default_model || modelsForProvider.value[0] || '';
    }
  }
);

// Load model lists when consolidation providers change
async function loadConsolidationModels(providerId: string, target: 'intake' | 'review' | 'sessionReport') {
  if (!providerId) {
    if (target === 'intake') intakeModelOptions.value = [];
    if (target === 'review') reviewModelOptions.value = [];
    if (target === 'sessionReport') sessionReportModelOptions.value = [];
    return;
  }
  try {
    const data = await apiGet<{ models?: string[] }>(`/api/v1/providers/${providerId}/models`);
    const models = Array.isArray(data.models) ? data.models : [];
    if (target === 'intake') intakeModelOptions.value = models;
    if (target === 'review') reviewModelOptions.value = models;
    if (target === 'sessionReport') sessionReportModelOptions.value = models;
  } catch {
    if (target === 'intake') intakeModelOptions.value = [];
    if (target === 'review') reviewModelOptions.value = [];
    if (target === 'sessionReport') sessionReportModelOptions.value = [];
  }
}

watch(() => formData.value.intake_provider, (v) => loadConsolidationModels(v, 'intake'));
watch(() => formData.value.review_provider, (v) => loadConsolidationModels(v, 'review'));
watch(() => formData.value.session_report_provider, (v) => loadConsolidationModels(v, 'sessionReport'));
</script>

<template>
  <v-card rounded="xl" class="panel">
    <v-card-title class="d-flex align-center justify-space-between">
      <span>{{ t('agents.title') }}</span>
      <div>
        <v-btn variant="text" size="small" @click="loadAgents" :loading="loading">
          {{ t('agents.actions.refresh') }}
        </v-btn>
        <v-btn variant="text" size="small" prepend-icon="mdi-auto-fix" @click="goToWizard">
          {{ t('agents.setupWizard') }}
        </v-btn>
        <v-btn
          variant="text"
          size="small"
          prepend-icon="mdi-download"
          :loading="importLoading"
          @click="triggerImport"
        >
          Import
        </v-btn>
        <v-btn color="primary" size="small" @click="openCreate">
          {{ t('agents.actions.add') }}
        </v-btn>
      </div>

      <!-- Hidden file input for agent import -->
      <input
        ref="importInput"
        type="file"
        accept=".agent,.tar.gz,application/gzip"
        style="display: none"
        @change="handleImport"
      />
    </v-card-title>

    <v-card-text>
      <v-alert v-if="error" type="error" closable @click:close="error = ''" class="mb-4">
        {{ error }}
      </v-alert>
      <v-alert v-if="successMsg" type="success" closable @click:close="successMsg = ''" class="mb-4">
        {{ successMsg }}
      </v-alert>

      <v-progress-linear v-if="loading" indeterminate class="mb-4" />

      <v-table v-if="!loading && agents.length" density="comfortable">
        <thead>
          <tr>
            <th>{{ t('agents.columns.name') }}</th>
            <th>{{ t('agents.columns.provider') }}</th>
            <th>{{ t('agents.columns.model') }}</th>
            <th>{{ t('agents.columns.reasoning') }}</th>
            <th>{{ t('agents.columns.tools') }}</th>
            <th>{{ t('agents.columns.updated') }}</th>
            <th>{{ t('agents.columns.actions') }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="a in agents" :key="a.id">
            <td>
              <div class="d-flex align-center ga-2">
                <strong>{{ a.name || a.id }}</strong>
                <v-chip v-if="a.id === 'default'" size="x-small" color="primary" variant="tonal">
                  {{ t('agents.defaultBadge') }}
                </v-chip>
              </div>
              <div v-if="a.description" class="text-caption text-medium-emphasis">{{ a.description }}</div>
            </td>
            <td>{{ a.model?.provider || '—' }}</td>
            <td>{{ a.model?.model_id || '—' }}</td>
            <td>
              <v-chip v-if="a.reasoning?.enabled" size="small" color="success" variant="tonal">
                {{ a.reasoning?.effort }}
              </v-chip>
              <span v-else class="text-medium-emphasis">{{ t('agents.reasoningOff') }}</span>
            </td>
            <td>{{ toolCount(a) }}</td>
            <td class="text-caption">{{ formatDate(a.updated_at_unix_ms) }}</td>
            <td>
              <v-btn variant="text" size="x-small" @click="openEdit(a)">
                {{ t('agents.actions.edit') }}
              </v-btn>
              <v-btn
                variant="text" size="x-small"
                :loading="exportLoading === a.id"
                @click="openExportDialog(a.id)"
              >
                Export
              </v-btn>
              <v-btn
                v-if="a.id !== 'default'"
                variant="text" size="x-small" color="error"
                @click="deleteAgent(a.id)"
              >
                {{ t('agents.actions.delete') }}
              </v-btn>
              <v-tooltip v-else activator="parent" location="bottom">
                {{ t('agents.cannotDeleteDefault') }}
              </v-tooltip>
            </td>
          </tr>
        </tbody>
      </v-table>

      <v-empty-state v-if="!loading && !agents.length"
        :title="t('agents.empty.title')"
        :text="t('agents.empty.description')"
      />
    </v-card-text>

    <!-- Agent Create/Edit Dialog -->
    <v-dialog v-model="showForm" max-width="860" scrollable>
      <v-card>
        <v-card-title>
          {{ isNew ? t('agents.form.createTitle') : t('agents.form.editTitle', { id: formData.id }) }}
        </v-card-title>

        <v-card-text>
          <v-tabs v-model="formTab" class="mb-4">
            <v-tab value="identity">{{ t('agents.form.tabs.identity') }}</v-tab>
            <v-tab value="model">{{ t('agents.form.tabs.model') }}</v-tab>
            <v-tab value="consolidation">Consolidation</v-tab>
            <v-tab value="reasoning">{{ t('agents.form.tabs.reasoning') }}</v-tab>
            <v-tab value="active">{{ t('agents.form.tabs.active') }}</v-tab>
            <v-tab value="budget">{{ t('agents.form.tabs.budget') }}</v-tab>
            <v-tab value="tools">{{ t('agents.form.tabs.tools') }}</v-tab>
          </v-tabs>

          <v-tabs-window v-model="formTab">
            <!-- Identity -->
            <v-tabs-window-item value="identity">
              <v-text-field
                v-model="formData.id"
                :label="t('agents.form.id')"
                disabled
                :hint="isNew ? t('agents.form.idAutoHint') : t('agents.form.idHint')"
                persistent-hint
              />
              <v-text-field v-model="formData.name"
                :label="t('agents.form.name')"
              />
              <v-text-field v-model="formData.description"
                :label="t('agents.form.description')"
              />
              <v-textarea v-model="formData.identity"
                :label="t('agents.form.systemPrompt')"
                rows="4"
                auto-grow
              />
              <v-text-field v-model="formData.avatar"
                :label="t('agents.form.avatar')"
                :hint="t('agents.form.avatarHint')"
                persistent-hint
              />
            </v-tabs-window-item>

            <!-- Model -->
            <v-tabs-window-item value="model">
              <v-select v-model="formData.model_provider"
                :label="t('agents.form.provider')"
                :hint="t('agents.form.providerHint')"
                :items="providers.map((p) => p.provider_id)"
                persistent-hint
              />
              <v-combobox v-model="formData.model_id"
                :label="t('agents.form.modelId')"
                :items="modelsForProvider"
                :loading="modelsLoading"
                :hint="t('agents.form.modelHint')"
                persistent-hint
              />
              <v-slider v-model="formData.temperature"
                :label="t('agents.form.temperature')"
                :min="0" :max="2" :step="0.05"
                thumb-label
              />
              <v-select v-model="formData.default_vision_model"
                :label="t('agents.form.visionModel')"
                :hint="t('agents.form.visionModelHint')"
                :items="visionModelOptions"
                item-title="label"
                item-value="value"
                persistent-hint
                clearable
              />
            </v-tabs-window-item>

            <!-- Consolidation Models -->
            <v-tabs-window-item value="consolidation">
              <p class="text-body-2 text-medium-emphasis mb-4">
                Override the provider/model used for each consolidation type. Leave empty to use the agent's default provider/model.
              </p>

              <!-- Intake -->
              <div class="text-subtitle-2 mb-2">Intake</div>
              <v-row dense>
                <v-col cols="6">
                  <v-select v-model="formData.intake_provider"
                    label="Intake Provider"
                    :items="providerOptions"
                    item-title="label"
                    item-value="value"
                    clearable
                    hint="Empty = default"
                    persistent-hint
                  />
                </v-col>
                <v-col cols="6">
                  <v-select v-model="formData.intake_model"
                    label="Intake Model"
                    :items="intakeModelOptions"
                    item-title="label"
                    item-value="value"
                    clearable
                    hint="Empty = default"
                    persistent-hint
                  />
                </v-col>
              </v-row>

              <v-divider class="my-4" />

              <!-- Review -->
              <div class="text-subtitle-2 mb-2">Review</div>
              <v-row dense>
                <v-col cols="6">
                  <v-select v-model="formData.review_provider"
                    label="Review Provider"
                    :items="providerOptions"
                    item-title="label"
                    item-value="value"
                    clearable
                    hint="Empty = default"
                    persistent-hint
                  />
                </v-col>
                <v-col cols="6">
                  <v-select v-model="formData.review_model"
                    label="Review Model"
                    :items="reviewModelOptions"
                    item-title="label"
                    item-value="value"
                    clearable
                    hint="Empty = default"
                    persistent-hint
                  />
                </v-col>
              </v-row>

              <v-divider class="my-4" />

              <!-- Session Reporting -->
              <div class="text-subtitle-2 mb-2">Session Reporting</div>
              <v-row dense>
                <v-col cols="6">
                  <v-select v-model="formData.session_report_provider"
                    label="Session Report Provider"
                    :items="providerOptions"
                    item-title="label"
                    item-value="value"
                    clearable
                    hint="Empty = default"
                    persistent-hint
                  />
                </v-col>
                <v-col cols="6">
                  <v-select v-model="formData.session_report_model"
                    label="Session Report Model"
                    :items="sessionReportModelOptions"
                    item-title="label"
                    item-value="value"
                    clearable
                    hint="Empty = default"
                    persistent-hint
                  />
                </v-col>
              </v-row>
            </v-tabs-window-item>

            <!-- Reasoning -->
            <v-tabs-window-item value="reasoning">
              <v-switch v-model="formData.reasoning_enabled"
                :label="t('agents.form.reasoningEnabled')"
                color="primary"
              />
              <v-select v-model="formData.reasoning_effort"
                :label="t('agents.form.reasoningEffort')"
                :items="['low', 'medium', 'high', 'max', 'xhigh']"
                :disabled="!formData.reasoning_enabled"
              />
              <v-switch v-model="formData.pad_context"
                :label="t('agents.form.padContext')"
                color="primary"
                class="mt-4"
              />
            </v-tabs-window-item>

            <!-- Active mode (#295) -->
            <v-tabs-window-item value="active">
              <v-switch :model-value="formData.active_enabled"
                :label="t('agents.form.activeEnabled')"
                :hint="t('agents.form.activeEnabledHint')"
                color="warning"
                persistent-hint
                @update:model-value="onActiveEnabledInput"
              />
              <p class="text-body-2 text-medium-emphasis mt-4 mb-2">
                {{ t('agents.form.activeIntro') }}
              </p>
              <v-text-field v-model="formData.active_cooldown_ms"
                :label="t('agents.form.activeCooldown')"
                :hint="t('agents.form.activeCooldownHint')"
                :error-messages="activeLimitError(formData.active_cooldown_ms)"
                type="number"
                persistent-hint
              />
              <v-text-field v-model="formData.active_max_steps"
                :label="t('agents.form.activeMaxSteps')"
                :hint="t('agents.form.activeMaxStepsHint')"
                :error-messages="activeLimitError(formData.active_max_steps)"
                type="number"
                persistent-hint
              />
              <v-text-field v-model="formData.active_daily_step_budget"
                :label="t('agents.form.activeDailyStepBudget')"
                :hint="t('agents.form.activeDailyStepBudgetHint')"
                :error-messages="activeLimitError(formData.active_daily_step_budget)"
                type="number"
                persistent-hint
              />
              <v-text-field v-model="formData.active_max_completion_tokens"
                :label="t('agents.form.activeMaxCompletionTokens')"
                :hint="t('agents.form.activeMaxCompletionTokensHint')"
                :error-messages="activeLimitError(formData.active_max_completion_tokens)"
                type="number"
                persistent-hint
              />
              <v-text-field v-model="formData.active_model"
                :label="t('agents.form.activeModel')"
                :hint="t('agents.form.activeModelHint')"
                persistent-hint
                clearable
              />
              <v-textarea v-model="formData.active_mission_text"
                :label="t('agents.form.activeMission')"
                :hint="t('agents.form.activeMissionHint')"
                persistent-hint
                rows="4"
                auto-grow
              />
            </v-tabs-window-item>

            <!-- Budget -->
            <v-tabs-window-item value="budget">
              <v-text-field v-model="formData.max_chain_steps"
                :label="t('agents.form.maxChainSteps')"
                type="number"
              />
              <v-text-field v-model="formData.max_tool_calls_per_chain"
                :label="t('agents.form.maxToolCallsPerChain')"
                type="number"
              />
              <v-text-field v-model="formData.timeout_seconds"
                :label="t('agents.form.timeoutSeconds')"
                type="number"
              />
              <v-text-field v-model="formData.context_window"
                :label="t('agents.form.contextWindow')"
                type="number"
                hint="0 = uncapped (use provider/model limit)"
                persistent-hint
              />
              <v-text-field v-model="formData.episodic_token_budget"
                :label="t('agents.form.episodicTokenBudget')"
                type="number"
              />
              <v-text-field v-model="formData.semantic_token_budget"
                :label="t('agents.form.semanticTokenBudget')"
                type="number"
              />
              <v-text-field v-model="formData.perspectives_token_budget"
                :label="t('agents.form.perspectivesTokenBudget')"
                type="number"
              />
              <v-text-field v-model="formData.memory_file_token_budget"
                :label="t('agents.form.memoryFileTokenBudget')"
                type="number"
              />
              <v-text-field v-model="formData.ambient_context_limit"
                :label="t('agents.form.ambientContextLimit')"
                type="number"
              />
              <v-text-field v-model="formData.session_report_token_budget"
                :label="t('agents.form.sessionReportTokenBudget')"
                type="number"
                hint="Max tokens for session reports in active memory"
                persistent-hint
              />
              <v-text-field v-model="formData.consolidation_tool_budget"
                :label="t('agents.form.consolidationToolBudget')"
                type="number"
              />
              <v-text-field v-model="formData.max_tool_result_chars"
                label="Max tool result (chars)"
                type="number"
                hint="Tool outputs exceeding this many characters are truncated. Default: 75000 (~25k tokens)."
                persistent-hint
              />
              <v-text-field v-model="formData.max_turn_age_days"
                label="Turn retention (days)"
                type="number"
                hint="Archives turns older than N days to cold storage. 0 = keep all in primary storage."
                persistent-hint
              />
              <v-text-field v-model="formData.intake_interval"
                :label="t('agents.form.intakeInterval')"
                :hint="t('agents.form.intakeIntervalHint')"
                persistent-hint
                placeholder="0 * * * *"
              />
              <v-textarea v-model="formData.intake_prompt"
                :label="t('agents.form.intakePrompt')"
                :hint="t('agents.form.intakePromptHint')"
                persistent-hint
                rows="2"
                auto-grow
              />
            </v-tabs-window-item>

            <!-- Tools -->
            <v-tabs-window-item value="tools">
              <p class="text-caption text-medium-emphasis mb-2">
                {{ t('agents.form.toolsHint') }}
              </p>
              <div class="d-flex ga-2 mb-3">
                <v-btn size="x-small" variant="tonal" @click="enableAllTools">
                  {{ t('agents.form.enableAll') }}
                </v-btn>
                <v-btn size="x-small" variant="tonal" @click="clearTools">
                  {{ t('agents.form.clearAll') }}
                </v-btn>
              </div>

              <div class="d-flex flex-column ga-4" style="min-height: 300px;">
                <!-- Tool list (top) -->
                <div style="max-height: 300px; overflow-y: auto;" class="border rounded">
                  <v-list density="compact">
                    <v-list-item
                      v-for="tool in sortedTools"
                      :key="tool.name"
                      :active="selectedToolName === tool.name"
                      @click="selectTool(tool.name)"
                      density="compact"
                      :title="tool.name"
                    >
                      <template #prepend>
                        <v-checkbox
                          :model-value="isToolEnabled(tool.name)"
                          @update:model-value="toggleTool(tool.name)"
                          @click.stop
                          density="compact"
                          hide-details
                          color="primary"
                        />
                      </template>
                      <template #append>
                        <v-icon v-if="isToolEnabled(tool.name)" size="x-small" color="success">mdi-check-circle</v-icon>
                      </template>
                    </v-list-item>
                  </v-list>
                  <p v-if="tools.length === 0" class="text-caption text-medium-emphasis pa-3">
                    {{ t('agents.form.noToolsLoaded') }}
                  </p>
                </div>

                <!-- Detail panel (below) -->
                <div class="flex-grow-1">
                  <v-card v-if="selectedTool" variant="tonal" class="pa-4">
                    <div class="d-flex align-center mb-3">
                      <v-icon class="mr-2" color="primary">mdi-tools</v-icon>
                      <span class="text-h6">{{ selectedTool.name }}</span>
                      <v-spacer />
                      <v-chip
                        :color="isToolEnabled(selectedTool.name) ? 'success' : 'default'"
                        size="small"
                        variant="tonal"
                      >
                        {{ isToolEnabled(selectedTool.name) ? 'Enabled' : 'Disabled' }}
                      </v-chip>
                    </div>
                    <p class="text-body-2 mb-3">{{ selectedTool.description }}</p>
                    <template v-if="selectedTool.parameters && selectedTool.parameters.length > 0">
                      <v-divider class="mb-3" />
                      <div class="text-subtitle-2 mb-2">Tool Schema</div>
                      <v-table density="compact">
                        <thead>
                          <tr>
                            <th>Name</th>
                            <th>Type</th>
                            <th>Req</th>
                            <th>Description</th>
                          </tr>
                        </thead>
                        <tbody>
                          <tr v-for="param in selectedTool.parameters" :key="param.name">
                            <td class="font-weight-medium">{{ param.name }}</td>
                            <td>
                              <v-chip size="x-small" variant="outlined">{{ param.type }}</v-chip>
                            </td>
                            <td>
                              <v-icon v-if="param.required" size="small" color="error">mdi-asterisk</v-icon>
                              <span v-else class="text-medium-emphasis">—</span>
                            </td>
                            <td class="text-caption">{{ param.description }}</td>
                          </tr>
                        </tbody>
                      </v-table>
                    </template>
                    <template v-if="selectedTool.config_parameters && selectedTool.config_parameters.length > 0">
                      <v-divider class="mb-3" />
                      <div class="text-subtitle-2 mb-2">Config Parameters</div>
                      <v-table density="compact">
                        <thead>
                          <tr>
                            <th>Name</th>
                            <th>Type</th>
                            <th>Req</th>
                            <th>Description</th>
                          </tr>
                        </thead>
                        <tbody>
                          <tr v-for="param in selectedTool.config_parameters" :key="param.name">
                            <td class="font-weight-medium">{{ param.name }}</td>
                            <td>
                              <v-chip size="x-small" variant="outlined">{{ param.type }}</v-chip>
                            </td>
                            <td>
                              <v-icon v-if="param.required" size="small" color="error">mdi-asterisk</v-icon>
                            <span v-else class="text-medium-emphasis">—</span>
                            </td>
                            <td class="text-caption">{{ param.description }}</td>
                          </tr>
                        </tbody>
                      </v-table>
                    </template>
                    <p v-if="(!selectedTool.parameters || selectedTool.parameters.length === 0) && (!selectedTool.config_parameters || selectedTool.config_parameters.length === 0)" class="text-caption text-medium-emphasis">
                      No configuration parameters.
                    </p>

                    <!-- Tool-specific config UI -->
                    <template v-if="isToolEnabled(selectedTool.name)">
                      <v-divider class="mb-3" />

                      <!-- File tool config -->
                      <template v-if="selectedTool.name === 'file'">
                        <div class="text-subtitle-2 mb-2">{{ t('agents.form.fileToolConfigTitle') }}</div>
                        <v-switch
                          v-model="fileToolConfig.restrict_to_workspace"
                          :label="t('agents.form.fileRestrictToWorkspace')"
                          density="compact"
                          hide-details
                          color="primary"
                        />
                        <v-text-field
                          v-model="fileToolConfig.workspace_root"
                          :label="t('agents.form.fileWorkspaceRoot')"
                          :hint="t('agents.form.fileWorkspaceRootHint')"
                          persistent-hint
                          density="compact"
                          class="mt-2"
                        />
                        <v-combobox
                          v-model="fileToolConfig.path_allowlist"
                          :label="t('agents.form.filePathAllowlist')"
                          :hint="t('agents.form.filePathAllowlistHint')"
                          persistent-hint
                          multiple
                          chips
                          closable-chips
                          clearable
                          density="compact"
                          class="mt-2"
                        />
                        <v-combobox
                          v-model="fileToolConfig.path_denylist"
                          :label="t('agents.form.filePathDenylist')"
                          :hint="t('agents.form.filePathDenylistHint')"
                          persistent-hint
                          multiple
                          chips
                          closable-chips
                          clearable
                          density="compact"
                          class="mt-2"
                        />
                      </template>

                      <!-- Stored links config -->
                      <template v-if="selectedTool.name === 'stored_links'">
                        <div class="d-flex align-center mb-2">
                          <span class="text-subtitle-2">Configured Links</span>
                          <v-spacer />
                          <v-btn size="x-small" variant="tonal" @click="addStoredLink">Add</v-btn>
                        </div>
                        <div v-for="(link, i) in storedLinksConfig" :key="i" class="d-flex ga-2 mb-2">
                          <v-text-field v-model="link.label" label="Label" density="compact" hide-details style="max-width: 180px;" @input="onStoredLinkLabel(i)" :hint="link.id ? `id: ${link.id}` : ''" persistent-hint />
                          <v-text-field v-model="link.url" label="URL" density="compact" hide-details class="flex-grow-1" />
                          <v-btn size="small" icon variant="text" @click="removeStoredLink(i)"><v-icon>mdi-close</v-icon></v-btn>
                        </div>
                        <p v-if="storedLinksConfig.length === 0" class="text-caption text-medium-emphasis">
                          No stored links configured. Click Add to create one.
                        </p>
                      </template>

                      <!-- RSS feeds config -->
                      <template v-if="selectedTool.name === 'rss'">
                        <div class="d-flex align-center mb-2">
                          <span class="text-subtitle-2">Configured Feeds</span>
                          <v-spacer />
                          <v-btn size="x-small" variant="tonal" @click="addRssFeed">Add</v-btn>
                        </div>
                        <div v-for="(feed, i) in rssFeedsConfig" :key="i" class="d-flex ga-2 mb-2">
                          <v-text-field v-model="feed.label" label="Label" density="compact" hide-details style="max-width: 180px;" @input="onRssFeedLabel(i)" :hint="feed.id ? `id: ${feed.id}` : ''" persistent-hint />
                          <v-text-field v-model="feed.url" label="URL" density="compact" hide-details class="flex-grow-1" />
                          <v-btn size="small" icon variant="text" @click="removeRssFeed(i)"><v-icon>mdi-close</v-icon></v-btn>
                        </div>
                        <p v-if="rssFeedsConfig.length === 0" class="text-caption text-medium-emphasis">
                          No RSS feeds configured. Click Add to create one.
                        </p>
                      </template>
                    </template>
                    <p v-else-if="selectedTool" class="text-caption text-medium-emphasis mt-2">
                      Enable this tool to configure its options.
                    </p>
                  </v-card>
                  <v-card v-else variant="outlined" class="pa-4 text-center text-medium-emphasis">
                    <v-icon size="large" class="mb-2">mdi-hand-point-left</v-icon>
                    <p class="text-body-2">Select a tool to view its details</p>
                  </v-card>
                </div>
              </div>
              <v-divider class="my-4" />

              <div class="text-subtitle-2 mb-1">Allowed Nodes</div>
              <p class="text-caption text-medium-emphasis mb-2">
                Restrict which connected nodes this agent can execute tools on.
                Leave empty to allow all nodes.
              </p>
              <v-combobox
                v-model="formData.allowed_nodes"
                :items="availableNodes"
                label="Allowed Nodes"
                hint="Type node names or select from connected nodes"
                persistent-hint
                multiple
                chips
                closable-chips
                clearable
                density="compact"
              />
            </v-tabs-window-item>
          </v-tabs-window>
        </v-card-text>

        <v-card-actions>
          <v-spacer />
          <v-btn variant="text" @click="closeForm">
            {{ t('agents.form.cancel') }}
          </v-btn>
          <v-btn color="primary" @click="submitForm">
            {{ isNew ? t('agents.form.create') : t('agents.form.save') }}
          </v-btn>
        </v-card-actions>
      </v-card>
    </v-dialog>

    <!-- Active mode warning (#295) -->
    <v-dialog v-model="showActiveWarning" max-width="560">
      <v-card>
        <v-card-title class="text-h6">
          {{ t('agents.form.activeWarningTitle') }}
        </v-card-title>
        <v-card-text class="text-body-2 pb-0">
          <p class="mb-3">{{ t('agents.form.activeWarningBody') }}</p>
          <p class="text-medium-emphasis mb-0">{{ t('agents.form.activeWarningAdvice') }}</p>
        </v-card-text>
        <v-card-actions>
          <v-spacer />
          <v-btn variant="text" @click="cancelActiveEnable">
            {{ t('agents.form.cancel') }}
          </v-btn>
          <v-btn color="warning" variant="flat" @click="confirmActiveEnable">
            {{ t('agents.form.activeWarningConfirm') }}
          </v-btn>
        </v-card-actions>
      </v-card>
    </v-dialog>

    <!-- Export Dialog -->
    <v-dialog v-model="showExportDialog" max-width="560">
      <v-card rounded="xl" class="pa-2">
        <v-card-title class="text-h6">
          Export Agent
          <span class="text-body-2 text-medium-emphasis ml-2">{{ exportTargetAgent }}</span>
        </v-card-title>
        <v-card-text>
          <p class="text-body-2 text-medium-emphasis mb-4">
            Choose which components to include. Core data (agent record, memory layers, memory files) is always included.
          </p>

          <div class="text-subtitle-2 mb-2">Core (always included)</div>
          <div class="text-body-2 text-medium-emphasis mb-4">
            Agent record · Memory layers · Memory files
          </div>

          <v-divider class="mb-3" />

          <div class="text-subtitle-2 mb-2">Optional Components</div>
          <v-checkbox v-model="exportFlags.ontology" label="Ontology (entities, properties)" density="compact" hide-details />
          <v-checkbox v-model="exportFlags.schedules" label="Schedules" density="compact" hide-details />
          <v-checkbox v-model="exportFlags.gallivanting" label="Gallivanting threads" density="compact" hide-details />
          <v-checkbox v-if="exportFlags.gallivanting" v-model="exportFlags.gallivantingHistory" label="Include gallivanting session history" density="compact" hide-details class="ml-6" />
          <v-checkbox v-model="exportFlags.diary" label="Diary entries" density="compact" hide-details />
          <v-checkbox v-model="exportFlags.luaScripts" label="Lua scripts" density="compact" hide-details />
          <v-checkbox v-model="exportFlags.attachments" label="Attachments" density="compact" hide-details />
          <v-checkbox v-model="exportFlags.promptLogs" label="Prompt logs" density="compact" hide-details />
          <v-checkbox v-model="exportFlags.embeddings" label="Embedding vectors" density="compact" hide-details hint="Include embedding data for semantic search" persistent-hint />

          <v-divider class="my-3" />

          <div class="text-subtitle-2 mb-2">Session Data</div>
          <v-checkbox v-model="exportFlags.sessions" label="Sessions + turns" density="compact" hide-details hint="Full conversation history. Significantly increases archive size." persistent-hint />
          <v-checkbox v-model="exportFlags.reports" label="Session reports" density="compact" hide-details hint="Consolidated summaries per session" persistent-hint />
          <v-expand-transition>
            <div v-if="exportFlags.sessions" class="pl-8 pt-2">
              <div class="text-caption text-medium-emphasis mb-1">Session chunking (optional — for progressive exports)</div>
              <v-row dense>
                <v-col cols="6">
                  <v-text-field
                    v-model.number="exportSessionOffset"
                    label="Offset"
                    type="number"
                    density="compact"
                    hide-details
                    hint="Skip first N sessions"
                    persistent-hint
                  />
                </v-col>
                <v-col cols="6">
                  <v-text-field
                    v-model.number="exportSessionLimit"
                    label="Limit"
                    type="number"
                    density="compact"
                    hide-details
                    hint="Max sessions (0 = all)"
                    persistent-hint
                  />
                </v-col>
              </v-row>
            </div>
          </v-expand-transition>
        </v-card-text>
        <v-card-actions>
          <v-spacer />
          <v-btn variant="text" @click="showExportDialog = false">Cancel</v-btn>
          <v-btn color="primary" @click="confirmExport">Export</v-btn>
        </v-card-actions>
      </v-card>
    </v-dialog>
  </v-card>
</template>

<style scoped>
.panel {
  max-width: 1200px;
  margin: 0 auto;
}
</style>
