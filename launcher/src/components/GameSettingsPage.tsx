import { useEffect, useRef, useState } from "react";
import { ArrowLeft, Check, ChevronDown, LoaderCircle, Play } from "lucide-react";
import type { Profile, TitleEntry } from "@/lib/types";
import { validateProfile } from "@/lib/args";
import { previewLaunch } from "@/lib/api";
import type { LaunchPreview } from "@/lib/api";
import { Button } from "@/components/ui/button";
import { ProfileEditor } from "@/components/ProfileEditor";

export interface ConfirmState {
  title: string;
  message: string;
  confirmLabel: string;
  onConfirm: () => void;
}

function errorText(e: unknown): string {
  return e instanceof Error ? e.message : String(e);
}

function sameProfile(a: Profile, b: Profile): boolean {
  return JSON.stringify(a) === JSON.stringify(b);
}

interface GameSettingsPageProps {
  title: TitleEntry;
  savedProfile: Profile | undefined;
  defaults: Profile;
  launching: boolean;
  onLaunch: (id: string, draft: Profile) => void;
  onSave: (id: string, draft: Profile) => void;
  onResetToGlobal: (id: string) => void;
  onBack: () => void;
  onDirtyChange: (dirty: boolean) => void;
  onConfirmRequest: (state: ConfirmState) => void;
}

export function GameSettingsPage({
  title,
  savedProfile,
  defaults,
  launching,
  onLaunch,
  onSave,
  onResetToGlobal,
  onBack,
  onDirtyChange,
  onConfirmRequest,
}: GameSettingsPageProps) {
  const customized = savedProfile !== undefined;
  const effective = savedProfile ?? defaults;
  const [draft, setDraft] = useState<Profile>(() => ({ ...effective }));
  const [devOpen, setDevOpen] = useState(false);
  const [preview, setPreview] = useState<LaunchPreview | null>(null);
  const [previewError, setPreviewError] = useState<string | null>(null);
  const previewSeq = useRef(0);
  const dirty = !sameProfile(draft, effective);
  const validationError = validateProfile(draft);

  useEffect(() => {
    onDirtyChange(dirty);
    return () => onDirtyChange(false);
  }, [dirty, onDirtyChange]);

  useEffect(() => {
    if (!savedProfile) setDraft({ ...defaults });
  }, [savedProfile, defaults]);

  useEffect(() => {
    if (!devOpen) {
      setPreview(null);
      setPreviewError(null);
      return;
    }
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
  }, [draft, title.id, devOpen]);

  const askResetToGlobal = () => {
    const doReset = () => onResetToGlobal(title.id);
    if (dirty) {
      onConfirmRequest({
        title: "Use global settings?",
        message: "This discards your unsaved changes for this game and removes its custom profile. The game will follow the global settings from now on.",
        confirmLabel: "Use global settings",
        onConfirm: doReset,
      });
    } else {
      doReset();
    }
  };

  return (
    <div className="min-h-0 flex-1 overflow-y-auto">
      <div className="mx-auto w-full max-w-[880px] px-4 pb-6 pt-3">
        <Button variant="ghost" size="sm" onClick={onBack}>
          <ArrowLeft />
          Library
        </Button>
        <div className="mt-2 flex flex-wrap items-start justify-between gap-3">
          <div className="min-w-0">
            <h2 className="truncate text-xl font-semibold text-foreground">{title.displayName}</h2>
            <p className="mt-0.5 text-[11px] text-muted-foreground">
              {customized
                ? "This game has its own settings."
                : "This game uses the global settings."}
            </p>
          </div>
          <div className="flex shrink-0 gap-2">
            {customized ? (
              <Button variant="ghost" size="sm" onClick={askResetToGlobal}>
                Use global settings
              </Button>
            ) : null}
            <Button
              size="sm"
              variant="secondary"
              disabled={!dirty || validationError !== null}
              onClick={() => onSave(title.id, draft)}
            >
              <Check />
              Save profile
            </Button>
            <Button size="sm" disabled={launching || validationError !== null} onClick={() => onLaunch(title.id, draft)}>
              {launching ? <LoaderCircle className="animate-spin" /> : <Play />}
              {launching ? "Launching…" : "Play"}
            </Button>
          </div>
        </div>
        {dirty ? (
          <p className="mt-1.5 text-[11px] text-muted-foreground">
            Unsaved changes are saved automatically when you press Play.
          </p>
        ) : null}
        {validationError ? (
          <p className="mt-1.5 text-[11px] text-destructive">{validationError}</p>
        ) : null}

        <div className="mt-3 rounded-md border border-border bg-card/40">
          <ProfileEditor value={draft} onChange={setDraft} variant="user" />
          <div className="border-t border-border px-4 py-2.5">
            <button
              type="button"
              onClick={() => setDevOpen(!devOpen)}
              aria-expanded={devOpen}
              className="flex w-full items-center gap-1.5 text-left text-[12px] font-medium text-foreground"
            >
              <ChevronDown className={devOpen ? "size-3.5 rotate-180" : "size-3.5"} />
              Developer controls &amp; CLI preview
              <span className="ml-auto text-[11px] font-normal text-muted-foreground">
                logging, probes, exact launch command
              </span>
            </button>
            {devOpen ? (
              <div>
                <div className="-mx-4 mt-1 border-t border-border">
                  <ProfileEditor value={draft} onChange={setDraft} variant="developer" />
                </div>
                <div className="pb-2 pt-2">
                  <h4 className="mb-1.5 text-[11px] font-medium uppercase tracking-wider text-muted-foreground">
                    Launch preview (from Rust)
                  </h4>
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
            ) : null}
          </div>
        </div>
      </div>
    </div>
  );
}
