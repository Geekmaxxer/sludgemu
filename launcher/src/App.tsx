import { useEffect, useMemo, useRef, useState } from "react";
import { AnimatePresence, motion } from "motion/react";
import { getCurrentWindow } from "@tauri-apps/api/window";
import {
  Activity,
  Check,
  Copy,
  FolderOpen,
  FolderSearch,
  Gamepad2,
  Library,
  LoaderCircle,
  Minus,
  Play,
  Plus,
  RefreshCw,
  Search,
  SlidersHorizontal,
  Square,
  Trash2,
  X,
} from "lucide-react";
import type { LauncherState, Profile, TitleEntry } from "@/lib/types";
import { DEFAULT_PROFILE } from "@/lib/types";
import { validateProfile } from "@/lib/args";
import {
  addTitleFromPicker,
  checkTitle,
  getState,
  launchTitle,
  previewLaunch,
  removeTitle,
  revealTitle,
  saveDefaults,
  saveProfile,
} from "@/lib/api";
import type { LaunchPreview, TitleStatus } from "@/lib/api";
import { cn } from "@/lib/utils";
import { Button } from "@/components/ui/button";
import { Input } from "@/components/ui/input";
import {
  Dialog,
  DialogClose,
  DialogContent,
  DialogDescription,
  DialogTitle,
} from "@/components/ui/dialog";
import { ArtworkImage } from "@/components/ArtworkImage";
import { VirtualList } from "@/components/VirtualList";
import { ProfileEditor } from "@/components/ProfileEditor";
import { DiagnosticsPanel } from "@/components/DiagnosticsPanel";

type Tab = "library" | "defaults" | "diagnostics";

function errorText(e: unknown): string {
  return e instanceof Error ? e.message : String(e);
}

function sameProfile(a: Profile, b: Profile): boolean {
  return JSON.stringify(a) === JSON.stringify(b);
}

function Titlebar() {
  const [maximized, setMaximized] = useState(false);

  useEffect(() => {
    const win = getCurrentWindow();
    let unlisten: (() => void) | undefined;
    let cancelled = false;
    win
      .isMaximized()
      .then((value) => {
        if (!cancelled) setMaximized(value);
      })
      .catch(() => undefined);
    win
      .onResized(() => {
        win
          .isMaximized()
          .then((value) => {
            if (!cancelled) setMaximized(value);
          })
          .catch(() => undefined);
      })
      .then((fn) => {
        if (cancelled) fn();
        else unlisten = fn;
      })
      .catch(() => undefined);
    return () => {
      cancelled = true;
      if (unlisten) unlisten();
    };
  }, []);

  const win = getCurrentWindow();
  return (
    <header
      data-tauri-drag-region
      className="flex h-11 shrink-0 select-none items-center gap-2 border-b border-border bg-[#101215] px-3"
    >
      <span className="flex size-6 items-center justify-center rounded-md bg-primary text-primary-foreground">
        <Gamepad2 className="size-4" />
      </span>
      <span className="text-[13px] font-semibold tracking-tight text-foreground">sludgemu</span>
      <span className="text-[11px] text-muted-foreground">launcher</span>
      <div className="flex-1" data-tauri-drag-region />
      <div className="flex items-center gap-1">
        <Button
          variant="ghost"
          size="icon"
          className="h-7 w-9"
          aria-label="Minimize"
          onMouseDown={(e) => e.stopPropagation()}
          onClick={() => void win.minimize().catch(() => undefined)}
        >
          <Minus className="size-4" />
        </Button>
        <Button
          variant="ghost"
          size="icon"
          className="h-7 w-9"
          aria-label={maximized ? "Restore" : "Maximize"}
          onMouseDown={(e) => e.stopPropagation()}
          onClick={() => void win.toggleMaximize().catch(() => undefined)}
        >
          {maximized ? <Copy className="size-3.5" /> : <Square className="size-3.5" />}
        </Button>
        <Button
          variant="ghost"
          size="icon"
          className="h-7 w-9 hover:bg-destructive/20 hover:text-destructive"
          aria-label="Close"
          onMouseDown={(e) => e.stopPropagation()}
          onClick={() => void win.close().catch(() => undefined)}
        >
          <X className="size-4" />
        </Button>
      </div>
    </header>
  );
}

interface DetailProps {
  title: TitleEntry;
  saved: Profile;
  defaults: Profile;
  launching: boolean;
  onLaunch: (id: string, draft: Profile) => void;
  onSave: (id: string, draft: Profile) => void;
  onRemove: (title: TitleEntry) => void;
  onError: (message: string) => void;
}

function TitleDetail({ title, saved, defaults, launching, onLaunch, onSave, onRemove, onError }: DetailProps) {
  const [draft, setDraft] = useState<Profile>(() => ({ ...saved }));
  const [status, setStatus] = useState<TitleStatus | null>(null);
  const dirty = !sameProfile(draft, saved);
  const validationError = validateProfile(draft);
  const [preview, setPreview] = useState<LaunchPreview | null>(null);
  const [previewError, setPreviewError] = useState<string | null>(null);
  const previewSeq = useRef(0);

  const loadStatus = () => {
    checkTitle(title.id)
      .then(setStatus)
      .catch((e) => onError(errorText(e)));
  };

  useEffect(loadStatus, [title.id]);

  useEffect(() => {
    const timer = setTimeout(() => {
      const seq = previewSeq.current + 1;
      previewSeq.current = seq;
      previewLaunch(title.id, draft)
        .then((next) => {
          if (previewSeq.current === seq) {
            setPreview(next);
            setPreviewError(null);
          }
        })
        .catch((e) => {
          if (previewSeq.current === seq) {
            setPreview(null);
            setPreviewError(errorText(e));
          }
        });
    }, 200);
    return () => clearTimeout(timer);
  }, [draft, title.id]);

  const applyPreset = (kind: "default" | "debug" | "capture") => {
    if (kind === "default") setDraft({ ...defaults });
    else if (kind === "debug")
      setDraft({ ...draft, gpuDebug: true, gpuDred: true, console: true, logLevel: "debug" });
    else setDraft({ ...draft, frameStats: true, frameDump: true });
  };

  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="flex flex-wrap gap-4 px-4 pb-3 pt-3">
        <ArtworkImage id={title.id} name={title.displayName} className="aspect-video w-[280px] max-w-full shrink-0 rounded-md border border-border" />
        <div className="min-w-[240px] flex-1">
          <h2 className="truncate text-base font-semibold text-foreground">{title.displayName}</h2>
          {title.publisher ? (
            <div className="truncate text-xs text-muted-foreground">{title.publisher}</div>
          ) : null}
          <Button
            size="lg"
            className="mt-3 w-full"
            disabled={launching || validationError !== null}
            onClick={() => onLaunch(title.id, draft)}
          >
            {launching ? <LoaderCircle className="animate-spin" /> : <Play />}
            {launching ? "Launching…" : "Play"}
          </Button>
          {dirty ? (
            <p className="mt-1.5 text-[11px] text-muted-foreground">
              Unsaved changes are saved automatically when you press Play.
            </p>
          ) : null}
          {validationError ? (
            <p className="mt-1.5 text-[11px] text-destructive">{validationError}</p>
          ) : null}
          <dl className="mt-3 space-y-1.5 text-xs">
            <div className="flex justify-between gap-3">
              <dt className="text-muted-foreground">Status</dt>
              <dd className="flex items-center gap-1.5 text-foreground">
                {status === null ? (
                  "Checking…"
                ) : status.exists && status.exeExists ? (
                  <span className="text-primary">Ready</span>
                ) : (
                  <span className="text-destructive">Media missing</span>
                )}
                <button
                  type="button"
                  className="rounded p-0.5 text-muted-foreground hover:text-foreground"
                  aria-label="Recheck title media"
                  onClick={loadStatus}
                >
                  <RefreshCw className="size-3" />
                </button>
              </dd>
            </div>
            {title.titleId ? (
              <div className="flex justify-between gap-3">
                <dt className="text-muted-foreground">Title ID</dt>
                <dd className="font-mono text-foreground">{title.titleId}</dd>
              </div>
            ) : null}
            {title.version ? (
              <div className="flex justify-between gap-3">
                <dt className="text-muted-foreground">Version</dt>
                <dd className="text-foreground">{title.version}</dd>
              </div>
            ) : null}
            <div className="flex justify-between gap-3">
              <dt className="shrink-0 text-muted-foreground">Package</dt>
              <dd className="break-all text-right font-mono text-[11px] text-foreground/80">
                {title.pathLabel}
              </dd>
            </div>
            <div className="flex justify-between gap-3">
              <dt className="shrink-0 text-muted-foreground">Executable</dt>
              <dd className="break-all text-right font-mono text-[11px] text-foreground/80">
                {title.exeName}
              </dd>
            </div>
          </dl>
          <div className="mt-3 flex gap-2">
            <Button
              variant="secondary"
              size="sm"
              onClick={() => revealTitle(title.id).catch((e) => onError(errorText(e)))}
            >
              <FolderSearch />
              Reveal
            </Button>
            <Button variant="ghost" size="sm" className="text-destructive" onClick={() => onRemove(title)}>
              <Trash2 />
              Remove
            </Button>
          </div>
        </div>
      </div>
      {title.description ? (
        <p className="px-4 pb-3 text-[11px] leading-relaxed text-muted-foreground">{title.description}</p>
      ) : null}
      <div className="border-t border-border">
        <div className="flex items-center justify-between px-4 pt-3">
          <h3 className="text-[11px] font-medium uppercase tracking-wider text-muted-foreground">
            Game profile
          </h3>
          <Button
            size="sm"
            variant="secondary"
            disabled={!dirty || validationError !== null}
            onClick={() => onSave(title.id, draft)}
          >
            <Check />
            Save profile
          </Button>
        </div>
        <div className="flex flex-wrap gap-1.5 px-4 pt-2">
          <Button variant="ghost" size="sm" onClick={() => applyPreset("default")}>
            Reset to defaults
          </Button>
          <Button variant="ghost" size="sm" onClick={() => applyPreset("debug")}>
            Debug preset
          </Button>
          <Button variant="ghost" size="sm" onClick={() => applyPreset("capture")}>
            Capture preset
          </Button>
        </div>
        <ProfileEditor value={draft} onChange={setDraft} />
        <div className="border-t border-border px-4 py-3">
          <h3 className="mb-1.5 text-[11px] font-medium uppercase tracking-wider text-muted-foreground">
            Launch preview (from Rust)
          </h3>
          {previewError ? (
            <p className="text-[11px] text-destructive">{previewError}</p>
          ) : preview ? (
            <div className="break-all font-mono text-[11px] leading-relaxed text-muted-foreground">
              {Object.entries(preview.env).map(([key, value]) => (
                <div key={key}>{key}={value}</div>
              ))}
              <div className="text-foreground/80">
                {preview.exeLabel}{" "}
                {preview.args.map((a) => (a.includes(" ") ? '"' + a + '"' : a)).join(" ")}
              </div>
            </div>
          ) : (
            <p className="text-[11px] text-muted-foreground">Resolving…</p>
          )}
        </div>
      </div>
    </div>
  );
}

interface DefaultsProps {
  defaults: Profile;
  onSave: (draft: Profile) => void;
}

function DefaultsPanel({ defaults, onSave }: DefaultsProps) {
  const [draft, setDraft] = useState<Profile>(() => ({ ...defaults }));
  const dirty = !sameProfile(draft, defaults);
  const validationError = validateProfile(draft);
  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto max-w-2xl px-4 py-3">
        <div className="flex items-center justify-between">
          <div>
            <h2 className="text-sm font-medium text-foreground">Default profile</h2>
            <p className="mt-0.5 max-w-md text-[11px] leading-relaxed text-muted-foreground">
              Applied to titles added later and offered as the reset target. Existing game
              profiles keep their own saved settings.
            </p>
          </div>
          <Button
            size="sm"
            disabled={!dirty || validationError !== null}
            onClick={() => onSave(draft)}
          >
            <Check />
            Save defaults
          </Button>
        </div>
        {validationError ? (
          <p className="mt-2 text-[11px] text-destructive">{validationError}</p>
        ) : null}
        <div className="mt-2 rounded-md border border-border bg-card">
          <ProfileEditor value={draft} onChange={setDraft} />
        </div>
      </div>
    </div>
  );
}

export function App() {
  const [state, setState] = useState<LauncherState | null>(null);
  const [loadError, setLoadError] = useState<string | null>(null);
  const [tab, setTab] = useState<Tab>("library");
  const [selectedId, setSelectedId] = useState<string | null>(null);
  const [search, setSearch] = useState("");
  const [adding, setAdding] = useState(false);
  const [launching, setLaunching] = useState<TitleEntry | null>(null);
  const [errorDialog, setErrorDialog] = useState<string | null>(null);
  const [removeTarget, setRemoveTarget] = useState<TitleEntry | null>(null);

  useEffect(() => {
    getState()
      .then((loaded) => {
        setState(loaded);
        setSelectedId((current) => current ?? loaded.titles[0]?.id ?? null);
      })
      .catch((e) => setLoadError(errorText(e)));
  }, []);

  const titles = useMemo(() => {
    const all = state?.titles ?? [];
    const q = search.trim().toLowerCase();
    if (!q) return all;
    return all.filter(
      (t) =>
        t.displayName.toLowerCase().includes(q) ||
        t.pathLabel.toLowerCase().includes(q) ||
        t.titleId.toLowerCase().includes(q)
    );
  }, [state, search]);

  const selected = state?.titles.find((t) => t.id === selectedId) ?? null;

  const refreshState = async () => {
    const loaded = await getState();
    setState(loaded);
    return loaded;
  };

  const handleAdd = async (kind: "exe" | "folder") => {
    setAdding(true);
    try {
      const entry = await addTitleFromPicker(kind);
      if (entry) {
        await refreshState();
        setSelectedId(entry.id);
        setTab("library");
      }
    } catch (e) {
      setErrorDialog(errorText(e));
    } finally {
      setAdding(false);
    }
  };

  const handleSaveProfile = async (id: string, draft: Profile) => {
    try {
      await saveProfile(id, draft);
      setState((current) =>
        current ? { ...current, profiles: { ...current.profiles, [id]: draft } } : current
      );
    } catch (e) {
      setErrorDialog(errorText(e));
    }
  };

  const handleSaveDefaults = async (draft: Profile) => {
    try {
      await saveDefaults(draft);
      setState((current) => (current ? { ...current, defaults: draft } : current));
    } catch (e) {
      setErrorDialog(errorText(e));
    }
  };

  const handleLaunch = async (id: string, draft: Profile) => {
    const entry = state?.titles.find((t) => t.id === id);
    if (!entry) return;
    setLaunching(entry);
    try {
      const saved = state?.profiles[id] ?? DEFAULT_PROFILE;
      if (!sameProfile(draft, saved)) await saveProfile(id, draft);
      await launchTitle(id);
      await getCurrentWindow().close();
    } catch (e) {
      setLaunching(null);
      setErrorDialog(errorText(e));
    }
  };

  const handleRemove = async () => {
    if (!removeTarget) return;
    const target = removeTarget;
    setRemoveTarget(null);
    try {
      await removeTitle(target.id);
      const loaded = await refreshState();
      setSelectedId((current) =>
        current === target.id ? loaded.titles[0]?.id ?? null : current
      );
    } catch (e) {
      setErrorDialog(errorText(e));
    }
  };

  const navButton = (id: Tab, label: string, Icon: typeof Library) => (
    <button
      type="button"
      onClick={() => setTab(id)}
      className={cn(
        "flex h-8 w-full items-center gap-2 rounded-md px-2.5 text-[13px] transition-colors max-[1180px]:justify-center max-[1180px]:px-0",
        tab === id
          ? "bg-secondary font-medium text-foreground"
          : "text-muted-foreground hover:bg-accent/60 hover:text-foreground"
      )}
    >
      <Icon className="size-4 shrink-0" />
      <span className="max-[1180px]:hidden">{label}</span>
    </button>
  );

  return (
    <div className="flex h-screen flex-col overflow-hidden bg-background text-foreground">
      <Titlebar />
      <div className="flex min-h-0 flex-1">
        <aside className="flex w-[204px] shrink-0 select-none flex-col gap-1 border-r border-border bg-[#101215] p-2 max-[1180px]:w-14 max-[1180px]:items-center">
          {navButton("library", "Library", Library)}
          {navButton("defaults", "Defaults", SlidersHorizontal)}
          {navButton("diagnostics", "Diagnostics", Activity)}
          <div className="flex-1" />
          <Button
            variant="secondary"
            className="w-full justify-start max-[1180px]:justify-center max-[1180px]:px-0"
            disabled={adding}
            onClick={() => void handleAdd("exe")}
          >
            {adding ? <LoaderCircle className="animate-spin" /> : <Plus />}
<span className="max-[1180px]:hidden">Add title…</span>
          </Button>
          <Button
            variant="ghost"
            className="w-full justify-start max-[1180px]:justify-center max-[1180px]:px-0"
            disabled={adding}
            onClick={() => void handleAdd("folder")}
          >
            <FolderOpen />
<span className="max-[1180px]:hidden">Add package folder…</span>
          </Button>
        </aside>

        <main className="flex min-w-0 flex-1 flex-col">
          {loadError ? (
            <div className="flex flex-1 items-center justify-center p-6">
              <div className="max-w-md text-center">
                <p className="text-sm font-medium text-destructive">Could not load the launcher data.</p>
                <p className="mt-1 break-words text-xs text-muted-foreground">{loadError}</p>
              </div>
            </div>
          ) : !state ? (
            <div className="flex flex-1 items-center justify-center gap-2 text-sm text-muted-foreground">
              <LoaderCircle className="size-4 animate-spin" />
              Loading library…
            </div>
          ) : (
            <motion.div
              key={tab}
              initial={{ opacity: 0 }}
              animate={{ opacity: 1 }}
              transition={{ duration: 0.15 }}
              className="flex min-h-0 flex-1 flex-col"
            >
              {tab === "library" ? (
                <>
                  <div className="flex min-h-0 flex-1">
                    <div className="flex w-[304px] shrink-0 flex-col border-r border-border max-[1180px]:w-[244px]">
                      <div className="flex h-12 shrink-0 items-center gap-2 border-b border-border px-3">
                        <h1 className="text-sm font-medium text-foreground">Library</h1>
                        <span className="rounded-full bg-secondary px-2 py-0.5 text-[11px] text-muted-foreground">
                          {state.titles.length}
                        </span>
                      </div>
                      <div className="relative shrink-0 border-b border-border px-3 py-2">
                        <Search className="pointer-events-none absolute left-5 top-1/2 size-3.5 -translate-y-1/2 text-muted-foreground" />
                        <Input
                          className="w-full pl-8"
                          placeholder="Search titles"
                          aria-label="Search titles"
                          value={search}
                          onChange={(e) => setSearch(e.target.value)}
                        />
                      </div>
                    <VirtualList
                      items={titles}
                      rowHeight={64}
                      className="min-h-0 flex-1"
                      empty={
                        <div className="flex flex-col items-center gap-2 px-6 pt-20 text-center">
                          <FolderOpen className="size-8 text-muted-foreground" />
                          <p className="text-sm font-medium text-foreground">
                            {search ? "No titles match your search." : "No titles yet"}
                          </p>
                          <p className="max-w-xs text-xs leading-relaxed text-muted-foreground">
                            {search
                              ? "Try a different search."
                              : "Add a title executable or a package folder with MicrosoftGame.Config. Nothing in the title folder is modified."}
                          </p>
                          {!search ? (
                            <Button className="mt-2" onClick={() => void handleAdd("exe")}>
                              <Plus />
                              Add title…
                            </Button>
                          ) : null}
                        </div>
                      }
                      renderRow={(title) => (
                        <button
                          type="button"
                          onClick={() => setSelectedId(title.id)}
                          onDoubleClick={() =>
                            void handleLaunch(title.id, state.profiles[title.id] ?? state.defaults)
                          }
                          className={cn(
                            "flex h-full w-full items-center gap-3 border-b border-border/60 px-3 text-left transition-colors",
                            selectedId === title.id ? "bg-accent" : "hover:bg-accent/50"
                          )}
                        >
                          <ArtworkImage key={title.id} id={title.id} name={title.displayName} className="h-11 w-[72px] rounded" />
                          <span className="min-w-0 flex-1">
                            <span className="block truncate text-[13px] font-medium text-foreground">
                              {title.displayName}
                            </span>
                            <span className="mt-0.5 block truncate font-mono text-[11px] text-muted-foreground">
                              {title.titleId ? title.titleId + "  ·  " : ""}
                              {title.exeName}
                            </span>
                          </span>
                          {selectedId === title.id ? <Play className="size-3.5 text-primary" /> : null}
                        </button>
                      )}
                    />
                    </div>
                    <div className="flex min-w-0 flex-1 flex-col bg-card/40">
                      {selected ? (
                        <TitleDetail
                          key={selected.id}
                          title={selected}
                          saved={state.profiles[selected.id] ?? state.defaults}
                          defaults={state.defaults}
                          launching={launching !== null}
                          onLaunch={(id, draft) => void handleLaunch(id, draft)}
                          onSave={(id, draft) => void handleSaveProfile(id, draft)}
                          onRemove={setRemoveTarget}
                          onError={setErrorDialog}
                        />
                      ) : (
                        <div className="flex flex-1 items-center justify-center p-6 text-center text-xs text-muted-foreground">
                          Select a title to see its profile.
                        </div>
                      )}
                    </div>
                  </div>
                </>
              ) : tab === "defaults" ? (
                <>
                  <div className="flex h-12 shrink-0 items-center border-b border-border px-4">
                    <h1 className="text-sm font-medium text-foreground">Default profile</h1>
                  </div>
                  <DefaultsPanel defaults={state.defaults} onSave={(draft) => void handleSaveDefaults(draft)} />
                </>
              ) : (
                <>
                  <div className="flex h-12 shrink-0 items-center border-b border-border px-4">
                    <h1 className="text-sm font-medium text-foreground">Diagnostics</h1>
                  </div>
                  <DiagnosticsPanel />
                </>
              )}
            </motion.div>
          )}
        </main>
      </div>

      <AnimatePresence>
        {launching ? (
          <motion.div
            key="launching"
            initial={{ opacity: 0, y: 8 }}
            animate={{ opacity: 1, y: 0 }}
            exit={{ opacity: 0, y: 8 }}
            transition={{ duration: 0.15 }}
            className="fixed bottom-4 right-4 z-50 flex items-center gap-2.5 rounded-md border border-border bg-popover px-3 py-2.5 shadow-xl"
          >
            <LoaderCircle className="size-4 animate-spin text-primary" />
            <div>
              <div className="text-[13px] font-medium text-foreground">Launching {launching.displayName}</div>
              <div className="text-[11px] text-muted-foreground">The launcher closes once sludgemu is running.</div>
            </div>
          </motion.div>
        ) : null}
      </AnimatePresence>

      <Dialog open={errorDialog !== null} onOpenChange={(open) => !open && setErrorDialog(null)}>
        <DialogContent>
          <DialogTitle>Something went wrong</DialogTitle>
          <DialogDescription className="break-words">{errorDialog}</DialogDescription>
          <div className="flex justify-end">
            <DialogClose asChild>
              <Button variant="secondary">Close</Button>
            </DialogClose>
          </div>
        </DialogContent>
      </Dialog>

      <Dialog open={removeTarget !== null} onOpenChange={(open) => !open && setRemoveTarget(null)}>
        <DialogContent>
          <DialogTitle>Remove from library?</DialogTitle>
          <DialogDescription>
            {removeTarget ? removeTarget.displayName : ""} will be removed from the launcher
            library. The title files themselves are not touched.
          </DialogDescription>
          <div className="flex justify-end gap-2">
            <DialogClose asChild>
              <Button variant="secondary">Cancel</Button>
            </DialogClose>
            <Button variant="destructive" onClick={() => void handleRemove()}>
              <Trash2 />
              Remove
            </Button>
          </div>
        </DialogContent>
      </Dialog>
    </div>
  );
}
