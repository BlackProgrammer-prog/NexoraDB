import { useEffect, useRef, useState } from 'react'
import { lifecycleApi, type LifecycleStatus, type ReleaseCheck } from '../features/updates/lifecycle'
import { useAuth } from '../features/auth/context/useAuth'
import { Button } from '../shared/components/ui/Button'

const date = (value?: number) => value ? new Date(value * 1000).toLocaleString() : 'Not recorded'

export function UpdatesPage() {
  const { user } = useAuth()
  const [status, setStatus] = useState<LifecycleStatus>()
  const [checks, setChecks] = useState<Partial<Record<'github' | 'pypi', ReleaseCheck>>>({})
  const [source, setSource] = useState<'github' | 'pypi'>('pypi')
  const [offline, setOffline] = useState(false)
  const [prerelease, setPrerelease] = useState(false)
  const [busy, setBusy] = useState(false)
  const [error, setError] = useState('')
  const [copied, setCopied] = useState('')
  const request = useRef<AbortController | null>(null)
  const admin = user?.role === 'admin'

  useEffect(() => {
    if (!admin) return
    const controller = new AbortController()
    request.current = controller
    lifecycleApi.status(controller.signal).then(result => {
      if (!controller.signal.aborted) setStatus(result)
    }).catch((reason: unknown) => {
      if (!controller.signal.aborted) setError(reason instanceof Error ? reason.message : 'Status unavailable')
    })
    return () => { controller.abort(); request.current?.abort() }
  }, [admin])

  async function run(check: boolean) {
    if (busy) return
    request.current?.abort()
    const controller = new AbortController()
    request.current = controller
    setBusy(true); setError('')
    try {
      if (check) {
        const result = await lifecycleApi.check(source, offline, prerelease, controller.signal)
        if (!controller.signal.aborted) setChecks(previous => ({ ...previous, [source]: result }))
      } else {
        const result = await lifecycleApi.status(controller.signal)
        if (!controller.signal.aborted) setStatus(result)
      }
    } catch (reason) {
      if (!controller.signal.aborted) setError(reason instanceof Error ? reason.message : 'Operation failed')
    } finally { if (!controller.signal.aborted) setBusy(false) }
  }
  async function copy(name: string, command: string) {
    try { await navigator.clipboard.writeText(command); setCopied(name) }
    catch { setError('Clipboard unavailable. Select and copy the displayed command.') }
  }
  if (!admin) return <p role="alert">Software updates require an interactive administrator session.</p>
  const view = status?.release_lifecycle
  const recovery = view?.maintenance_state === 'recovery_required' || view?.updates?.some(item =>
    ['recovery_required', 'installing', 'verifying_installation'].includes(item.state))
  return <div className="space-y-6">
    <header className="flex flex-wrap items-start justify-between gap-4">
      <div><h1 className="text-2xl font-semibold">Software updates</h1>
        <p className="mt-1 text-sm text-slate-600">Release checks, service health and installation history for this server.</p></div>
      <Button disabled={busy} variant="secondary" onClick={() => void run(false)}>Refresh status</Button>
    </header>
    {error && <p role="alert" className="rounded-lg bg-red-50 p-4 text-red-800">{error}</p>}
    {recovery && <div role="alert" className="rounded-lg border border-amber-300 bg-amber-50 p-4">
      <strong>Recovery inspection required</strong><p>Inspect the host before another installation. Recovery clearance requires verified runtime and storage evidence.</p></div>}
    <section className="grid gap-4 sm:grid-cols-3" aria-label="Server status">
      {[
        ['Server version', status?.current_version ?? 'Loading'],
        ['Service', status?.service?.state ?? (status?.service?.available === false ? 'Unavailable' : 'Unknown')],
        ['Maintenance', view?.maintenance_state ?? status?.maintenance.stage ?? 'Unknown'],
      ].map(([label, value]) => <div key={label} className="rounded-xl border border-slate-200 bg-white p-5">
        <p className="text-sm text-slate-500">{label}</p><p className="mt-2 text-xl font-semibold">{value}</p></div>)}
    </section>
    {status?.service?.error && <p role="status" className="text-sm text-amber-800">Service: {status.service.error}</p>}
    {view?.last_error && <p role="alert" className="text-red-700">Last update error: {view.last_error}</p>}
    {status?.errors?.filter(item => item.component !== 'service').map(item => <p key={item.component} role="status">{item.message}</p>)}
    <section className="space-y-4 rounded-xl border border-slate-200 bg-white p-5">
      <h2 className="text-lg font-semibold">Check releases</h2>
      <div className="flex flex-wrap items-center gap-4">
        <label>Source <select aria-label="Release source" value={source} onChange={event => setSource(event.target.value as 'github' | 'pypi')} className="rounded border p-2">
          <option value="pypi">PyPI</option><option value="github">GitHub</option></select></label>
        <label><input type="checkbox" checked={offline} onChange={event => setOffline(event.target.checked)} /> Offline cache</label>
        <label><input type="checkbox" checked={prerelease} onChange={event => setPrerelease(event.target.checked)} /> Include prereleases</label>
        <Button disabled={busy} onClick={() => void run(true)}>{busy ? 'Working...' : 'Check releases'}</Button>
      </div>
      <p className="text-sm text-slate-600">Sources are independent. A listed release still requires a trusted signed envelope and compatibility checks before installation.</p>
      {Object.entries(checks).map(([key, result]) => <div key={key} className="space-y-2">
        <h3 className="font-medium">{result.source} / {result.cached ? 'Cached' : 'Live'} / {date(result.checked_at)}</h3>
        {result.update_available !== undefined && <p>{result.update_available ? 'A newer release is available from this source.' : 'No newer release from this source.'}</p>}
        {result.warning && <p className="text-amber-800">{result.warning}</p>}
        {!result.releases.length && <p>No matching releases published by this source.</p>}
        <ul className="space-y-2">{result.releases.slice(0, 20).map(release => <li key={release.version} className="rounded-lg border border-slate-200 p-3">
          <strong>{release.version}</strong>{release.version === status?.current_version && <span> / Current version</span>}{release.newer_than_installed && <span> / Newer release</span>}
          <p className="whitespace-pre-wrap text-sm text-slate-600">{release.notes.slice(0, 4000)}</p></li>)}</ul>
      </div>)}
    </section>
    <section className="space-y-3 rounded-xl border border-slate-200 bg-white p-5">
      <h2 className="text-lg font-semibold">Install on the database host</h2>
      <p className="text-sm text-slate-600">Run these commands on the server. Replace VERSION and UPDATE_ID with the reviewed release and request. Installation shows an exact approval preview and requires local OS authority.</p>
      {Object.entries(status?.commands ?? {}).map(([name, command]) => <div key={name} className="flex flex-wrap items-center justify-between gap-2 rounded bg-slate-50 p-3">
        <code className="break-all text-sm">{command}</code><Button variant="ghost" onClick={() => void copy(name, command)}>{copied === name ? 'Copied' : 'Copy command'}</Button></div>)}
    </section>
    <section className="space-y-3 rounded-xl border border-slate-200 bg-white p-5">
      <h2 className="text-lg font-semibold">Update requests</h2>
      <p className="text-sm text-slate-500">Snapshot: {date(view?.updated_at)}. Refresh to follow progress.</p>
      {!view?.updates?.length && <p>No published update requests.</p>}
      {view?.updates?.map(item => <article key={item.id} className="space-y-2 rounded-lg border border-slate-200 p-4">
        <h3 className="font-semibold">{item.version} / {item.state.replaceAll('_', ' ')}</h3>
        <p className="break-all text-sm">Request: {item.id}</p>
        {item.scope && <p className="break-all text-sm">Installation scope: {item.scope}</p>}
        {item.artifact_digest && <p className="break-all font-mono text-xs">SHA-256: {item.artifact_digest}</p>}
        {item.requirements && <p>Restart: {item.requirements.restart ? 'Required' : 'Not required'} / Backup: {item.requirements.backup ? 'Required' : 'Not required'} / Migrations: {item.requirements.migration_count}</p>}
        <p>{item.last_step?.replaceAll('_', ' ')}</p>
        {item.total_bytes !== undefined && item.total_bytes > 0 && <label>Download {item.downloaded_bytes ?? 0} / {item.total_bytes} bytes <progress className="w-full" max={item.total_bytes} value={item.downloaded_bytes ?? 0} /></label>}
        {item.compatibility?.status && <p>Compatibility: {item.compatibility.status}</p>}
        {item.compatibility?.reasons?.map(reason => <p key={reason}>{reason}</p>)}
        {item.error && <p role="alert" className="text-red-700">{item.error}</p>}
        {item.release_notes && <details><summary>Release notes</summary><p className="whitespace-pre-wrap">{item.release_notes}</p></details>}
      </article>)}
    </section>
    <section className="rounded-xl border border-slate-200 bg-white p-5">
      <h2 className="mb-3 text-lg font-semibold">History</h2>
      {!view?.history?.length && <p>No published history.</p>}
      <ol className="space-y-2">{view?.history?.slice(-100).reverse().map((event, index) => <li key={`${event.id}-${event.at}-${index}`} className="break-all text-sm">
        <time>{date(event.at)}</time> / {event.id} / {event.step.replaceAll('_', ' ')}
      </li>)}</ol>
    </section>
  </div>
}
