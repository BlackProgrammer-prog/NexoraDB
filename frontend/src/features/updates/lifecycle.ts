import { httpClient } from '../../api/client/httpClient'

export interface UpdateRecord {
  id: string; version: string; state: string; last_step?: string; error?: string
  downloaded_bytes?: number; total_bytes?: number; release_notes?: string
  compatibility?: { status?: string; reasons?: string[] }; scope?: string
  artifact_digest?: string
  requirements?: { restart: boolean; backup: boolean; migration_count: number }
}
export interface LifecycleStatus {
  current_version: string
  installation_authority: string
  maintenance: { stage?: string }
  service?: { available: boolean; state?: string; error?: string }
  errors?: { component: string; message: string }[]
  release_lifecycle?: { current_version?: string; maintenance_state?: string; updated_at?: number
    updates?: UpdateRecord[]; history?: { id: string; step: string; at: number }[]; last_error?: string }
  commands: Record<string, string>
}
export interface ReleaseCheck {
  source: string; checked_at: number; cached: boolean; warning?: string
  update_available?: boolean
  releases: { version: string; notes: string; trusted_for_installation: boolean; newer_than_installed?: boolean }[]
}
export const lifecycleApi = {
  status: (signal?: AbortSignal) => httpClient.get<LifecycleStatus>('/system/lifecycle', { signal }),
  check: (source: 'github' | 'pypi', offline: boolean, prerelease: boolean, signal?: AbortSignal) =>
    httpClient.post<ReleaseCheck>('/system/lifecycle/check', { source, offline, prerelease }, { signal }),
}
