import { useCallback, useEffect, useState } from "react";
import { CircleCheck, CircleX, FolderOpen, RefreshCw } from "lucide-react";
import type { Diagnostics } from "@/lib/types";
import { getDiagnostics, openLogFolder } from "@/lib/api";
import { Button } from "@/components/ui/button";

function formatBytes(n: number): string {
  if (n < 1024) return n + " B";
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + " KiB";
  return (n / (1024 * 1024)).toFixed(1) + " MiB";
}

function StatusRow({ ok, label, detail }: { ok: boolean; label: string; detail: string }) {
  return (
    <div className="flex items-start gap-2.5 py-1.5">
      {ok ? (
        <CircleCheck className="mt-0.5 size-4 shrink-0 text-primary" />
      ) : (
        <CircleX className="mt-0.5 size-4 shrink-0 text-destructive" />
      )}
      <div className="min-w-0">
        <div className="text-[13px] text-foreground">{label}</div>
        <div className="break-all font-mono text-[11px] text-muted-foreground">{detail}</div>
      </div>
    </div>
  );
}

/**
 * Manual-refresh diagnostics only: no polling. Data loads when this tab is
 * opened and again only when Refresh is pressed. Status sits in a compact
 * left column; the log tail takes the remaining width.
 */
export function DiagnosticsPanel() {
  const [diag, setDiag] = useState<Diagnostics | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [busy, setBusy] = useState(false);

  const load = useCallback(async () => {
    setBusy(true);
    setError(null);
    try {
      setDiag(await getDiagnostics());
    } catch (e) {
      setError(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy(false);
    }
  }, []);

  useEffect(() => {
    void load();
  }, [load]);

  return (
    <div className="min-h-0 flex-1 overflow-y-auto p-4">
      <div className="mb-3 flex items-center justify-between">
        <h2 className="text-sm font-medium text-foreground">Diagnostics</h2>
        <div className="flex gap-2">
          <Button variant="secondary" size="sm" onClick={() => void load()} disabled={busy}>
            <RefreshCw className={busy ? "animate-spin" : undefined} />
            Refresh
          </Button>
          <Button
            variant="secondary"
            size="sm"
            disabled={!diag || !diag.sludgemuFound}
            onClick={() => {
              openLogFolder().catch((e) => setError(e instanceof Error ? e.message : String(e)));
            }}
          >
            <FolderOpen />
            Open log folder
          </Button>
        </div>
      </div>

      {error ? (
        <div className="mb-3 rounded-md border border-destructive/40 bg-destructive/10 px-3 py-2 text-xs text-destructive">
          {error}
        </div>
      ) : null}

      {diag ? (
        <div className="grid items-start gap-4 lg:grid-cols-[320px_minmax(0,1fr)]">
          <div className="rounded-md border border-border bg-card px-3 py-2">
            <StatusRow
              ok={diag.sludgemuFound}
              label={diag.sludgemuFound ? "sludgemu.exe found beside the launcher" : "sludgemu.exe not found beside the launcher"}
              detail={diag.sludgemuPathLabel}
            />
            <StatusRow
              ok={diag.logExists}
              label={
                diag.logExists
                  ? "sludgemu.log (" + formatBytes(diag.logSize) + ")"
                  : "No sludgemu.log yet"
              }
              detail={diag.logPathLabel}
            />
            <StatusRow
              ok={!diag.crashDumpExists}
              label={
                diag.crashDumpExists
                  ? "Crash dump present (" + formatBytes(diag.crashDumpSize) + ")"
                  : "No crash dump"
              }
              detail={diag.configPathLabel}
            />
          </div>
          <div className="min-w-0">
            <h3 className="mb-1.5 text-[11px] font-medium uppercase tracking-wider text-muted-foreground">
              Log tail
            </h3>
            <pre className="max-h-80 overflow-auto whitespace-pre-wrap break-words rounded-md border border-border bg-card p-3 font-mono text-[11px] leading-relaxed text-foreground/85">
              {diag.logTail.trim() ? diag.logTail : "The log is empty."}
            </pre>
            <p className="mt-3 text-[11px] leading-relaxed text-muted-foreground">
              Launching from here passes the same command line and environment a direct
              sludgemu.exe invocation would receive; logging, profiling and exit codes are
              unchanged. The launcher closes after a successful launch.
            </p>
          </div>
        </div>
      ) : (
        <p className="text-xs text-muted-foreground">Loading diagnostics…</p>
      )}
    </div>
  );
}
