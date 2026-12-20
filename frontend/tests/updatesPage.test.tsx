import { fireEvent, render, screen, waitFor } from '@testing-library/react'
import { beforeEach, expect, it, vi } from 'vitest'
import { UpdatesPage } from '../src/pages/UpdatesPage'
import { useAuth } from '../src/features/auth/context/useAuth'
import { lifecycleApi } from '../src/features/updates/lifecycle'
import { admin } from './helpers'
vi.mock('../src/features/auth/context/useAuth', () => ({ useAuth: vi.fn() }))
vi.mock('../src/features/updates/lifecycle', () => ({ lifecycleApi: { status: vi.fn(), check: vi.fn() } }))
beforeEach(() => {
  vi.clearAllMocks()
  vi.mocked(useAuth).mockReturnValue({ user: admin } as ReturnType<typeof useAuth>)
  vi.mocked(lifecycleApi.status).mockResolvedValue({
    current_version: '0.5.3', installation_authority: 'local_os_administrator', maintenance: { stage: 'running' },
    service: { available: false, error: 'systemd unavailable' },
    commands: { install: 'sudo nexoradb update install --id UPDATE_ID' },
    release_lifecycle: { maintenance_state: 'recovery_required', updates: [{ id: 'attempt-1', version: '0.5.4', state: 'recovery_required', error: 'Native probe rejected' }],
      history: [{ id: 'attempt-1', step: 'backup_verified', at: 10 }] },
  })
})
it('denies ordinary users without making a lifecycle request', () => {
  vi.mocked(useAuth).mockReturnValue({ user: { ...admin, role: 'application' } } as ReturnType<typeof useAuth>)
  render(<UpdatesPage />)
  expect(screen.getByRole('alert')).toHaveTextContent('administrator')
  expect(lifecycleApi.status).not.toHaveBeenCalled()
})
it('shows recovery, failed native probe and host-only approval guidance', async () => {
  render(<UpdatesPage />)
  await screen.findByText('Recovery inspection required')
  expect(screen.getByText('Native probe rejected')).toBeVisible()
  expect(screen.getByText('systemd unavailable', { exact: false })).toBeVisible()
  expect(screen.getByText('sudo nexoradb update install --id UPDATE_ID')).toBeVisible()
  expect(screen.queryByRole('button', { name: 'Install' })).toBeNull()
  expect(screen.getByText(/backup verified/)).toBeVisible()
})
it('keeps source results separate and renders release notes as text', async () => {
  vi.mocked(lifecycleApi.check)
    .mockResolvedValueOnce({ source: 'pypi:NexoraDataBase', checked_at: 100, cached: true, warning: 'Offline cache', releases: [{ version: '0.5.4', notes: '<script>bad()</script>', trusted_for_installation: false }] })
    .mockResolvedValueOnce({ source: 'github:owner/repo', checked_at: 200, cached: false, releases: [] })
  const { container } = render(<UpdatesPage />)
  await screen.findByText('Recovery inspection required')
  fireEvent.click(screen.getByRole('checkbox', { name: 'Offline cache' }))
  fireEvent.click(screen.getByRole('button', { name: 'Check releases' }))
  await screen.findByText('<script>bad()</script>')
  expect(container.querySelector('script')).toBeNull()
  expect(lifecycleApi.check).toHaveBeenCalledWith('pypi', true, false, expect.any(AbortSignal))
  fireEvent.change(screen.getByLabelText('Release source'), { target: { value: 'github' } })
  fireEvent.click(screen.getByRole('button', { name: 'Check releases' }))
  await screen.findByText('No matching releases published by this source.')
  expect(screen.getByText('<script>bad()</script>')).toBeVisible()
})
it('shows request errors and re-enables retry', async () => {
  vi.mocked(lifecycleApi.check).mockRejectedValue(new Error('Release cache missing'))
  render(<UpdatesPage />)
  await screen.findByText('Recovery inspection required')
  fireEvent.click(screen.getByRole('button', { name: 'Check releases' }))
  await screen.findByText('Release cache missing')
  await waitFor(() => expect(screen.getByRole('button', { name: 'Check releases' })).toBeEnabled())
})
