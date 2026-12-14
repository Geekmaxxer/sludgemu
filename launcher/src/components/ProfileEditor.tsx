import type { ReactNode } from "react";
import type { Profile } from "@/lib/types";
import { LIMITS } from "@/lib/args";
import { Input } from "@/components/ui/input";
import { Switch } from "@/components/ui/switch";
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from "@/components/ui/select";

interface SectionProps {
  title: string;
  children: ReactNode;
}

function Section({ title, children }: SectionProps) {
  return (
    <section className="border-b border-border px-4 py-3 last:border-b-0">
      <h3 className="mb-2.5 text-[11px] font-medium uppercase tracking-wider text-muted-foreground">
        {title}
      </h3>
      {children}
    </section>
  );
}

interface ToggleRowProps {
  label: string;
  hint: string;
  checked: boolean;
  onCheckedChange: (checked: boolean) => void;
}

function ToggleRow({ label, hint, checked, onCheckedChange }: ToggleRowProps) {
  return (
    <div className="flex items-center justify-between gap-3 py-1">
      <div className="min-w-0">
        <div className="truncate text-[13px] text-foreground">{label}</div>
        <div className="truncate text-[11px] text-muted-foreground">{hint}</div>
      </div>
      <Switch checked={checked} onCheckedChange={onCheckedChange} aria-label={label} />
    </div>
  );
}

interface FieldProps {
  label: string;
  children: ReactNode;
}

function Field({ label, children }: FieldProps) {
  return (
    <div className="min-w-0 py-1">
      <span className="mb-1 block text-[13px] text-foreground">{label}</span>
      {children}
    </div>
  );
}

interface EditorProps {
  value: Profile;
  onChange: (next: Profile) => void;
}

export function ProfileEditor({ value, onChange }: EditorProps) {
  const set = (patch: Partial<Profile>) => onChange({ ...value, ...patch });
  const num = (raw: string) => {
    const n = Number.parseInt(raw, 10);
    return Number.isNaN(n) ? 0 : n;
  };

  return (
    <div>
      <Section title="Launch">
        <div className="grid grid-cols-2 gap-x-4">
          <Field label="Console model">
            <Select value={value.model} onValueChange={(v) => set({ model: v as Profile["model"] })}>
              <SelectTrigger aria-label="Console model">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="auto">Auto-detect</SelectItem>
                <SelectItem value="series-x">Series X</SelectItem>
                <SelectItem value="series-s">Series S</SelectItem>
              </SelectContent>
            </Select>
          </Field>
          <Field label="Upscaler">
            <Select value={value.upscaler} onValueChange={(v) => set({ upscaler: v as Profile["upscaler"] })}>
              <SelectTrigger aria-label="Upscaler">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="fsr">FidelityFX (FSR)</SelectItem>
                <SelectItem value="dlss">DLSS</SelectItem>
              </SelectContent>
            </Select>
          </Field>
          <Field label="Log level">
            <Select value={value.logLevel} onValueChange={(v) => set({ logLevel: v as Profile["logLevel"] })}>
              <SelectTrigger aria-label="Log level">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="trace">Trace</SelectItem>
                <SelectItem value="debug">Debug</SelectItem>
                <SelectItem value="info">Info</SelectItem>
                <SelectItem value="warn">Warn</SelectItem>
                <SelectItem value="error">Error</SelectItem>
              </SelectContent>
            </Select>
          </Field>
          <ToggleRow
            label="Log console window"
            hint="--console"
            checked={value.console}
            onCheckedChange={(checked) => set({ console: checked })}
          />
        </div>
        <div className="mt-1.5">
          <label className="mb-1 block text-[13px] text-foreground" htmlFor="title-args">
            Title arguments
          </label>
          <Input
            id="title-args"
            className="font-mono text-xs"
            placeholder="Passed after --"
            maxLength={LIMITS.titleArgs}
            value={value.titleArgs}
            onChange={(e) => set({ titleArgs: e.target.value })}
          />
        </div>
      </Section>

      <Section title="Graphics">
        <div className="grid grid-cols-2 gap-x-4">
          <ToggleRow
            label="D3D12 debug layer"
            hint="--gpu-debug"
            checked={value.gpuDebug}
            onCheckedChange={(checked) => set({ gpuDebug: checked })}
          />
          <ToggleRow
            label="Device removal reports"
            hint="--gpu-dred"
            checked={value.gpuDred}
            onCheckedChange={(checked) => set({ gpuDred: checked })}
          />
          <ToggleRow
            label="Serialize GPU submissions"
            hint="--gpu-serialize"
            checked={value.gpuSerialize}
            onCheckedChange={(checked) => set({ gpuSerialize: checked })}
          />
          <ToggleRow
            label="WARP software rasterizer"
            hint="--gpu-warp"
            checked={value.gpuWarp}
            onCheckedChange={(checked) => set({ gpuWarp: checked })}
          />
          <ToggleRow
            label="Frame statistics log"
            hint="--frame-stats"
            checked={value.frameStats}
            onCheckedChange={(checked) => set({ frameStats: checked })}
          />
          <ToggleRow
            label="Skip pipeline warm-up"
            hint="--no-warm-pipelines"
            checked={value.noWarmPipelines}
            onCheckedChange={(checked) => set({ noWarmPipelines: checked })}
          />
        </div>
      </Section>

      <Section title="Overlay and environment">
        <div className="grid grid-cols-2 gap-x-4">
          <Field label="Overlay at startup">
            <Select value={value.overlay} onValueChange={(v) => set({ overlay: v as Profile["overlay"] })}>
              <SelectTrigger aria-label="Overlay at startup">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="inherit">Inherit</SelectItem>
                <SelectItem value="on">On</SelectItem>
                <SelectItem value="off">Off</SelectItem>
              </SelectContent>
            </Select>
          </Field>
          <Field label="Persistent shader cache">
            <Select value={value.shaderCache} onValueChange={(v) => set({ shaderCache: v as Profile["shaderCache"] })}>
              <SelectTrigger aria-label="Persistent shader cache">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="inherit">Inherit</SelectItem>
                <SelectItem value="on">Enabled</SelectItem>
                <SelectItem value="off">Disabled</SelectItem>
              </SelectContent>
            </Select>
          </Field>
          <Field label="Shader backend">
            <Select value={value.shaderBackend} onValueChange={(v) => set({ shaderBackend: v as Profile["shaderBackend"] })}>
              <SelectTrigger aria-label="Shader backend">
                <SelectValue />
              </SelectTrigger>
              <SelectContent>
                <SelectItem value="inherit">Inherit</SelectItem>
                <SelectItem value="dxil">DXIL</SelectItem>
                <SelectItem value="hlsl">HLSL</SelectItem>
              </SelectContent>
            </Select>
          </Field>
          <ToggleRow
            label="Validate DXIL output"
            hint="SLUDGE_DXIL_VALIDATE=1"
            checked={value.dxilValidate}
            onCheckedChange={(checked) => set({ dxilValidate: checked })}
          />
        </div>
        <p className="mt-1 text-[11px] leading-relaxed text-muted-foreground">
          Inherit leaves the launcher environment unchanged. On sets SLUDGE_OVERLAY=1 for
          this title; no extra command-line flag is added.
        </p>
      </Section>

      <Section title="Diagnostics">
        <div className="grid grid-cols-2 gap-x-4">
          <ToggleRow
            label="Dump a frame on F9"
            hint="--frame-dump"
            checked={value.frameDump}
            onCheckedChange={(checked) => set({ frameDump: checked })}
          />
          <Field label="Frame dump at (seconds)">
            <Input
              className="w-full text-right"
              type="number"
              min={0}
              max={LIMITS.frameDumpAtMax}
              aria-label="Frame dump at seconds, 0 means unset"
              value={value.frameDumpAt}
              onChange={(e) => set({ frameDumpAt: num(e.target.value) })}
            />
          </Field>
          <ToggleRow
            label="Break on unimplemented import"
            hint="--break-on-stub"
            checked={value.breakOnStub}
            onCheckedChange={(checked) => set({ breakOnStub: checked })}
          />
          <ToggleRow
            label="CPU profile output"
            hint="--profile"
            checked={value.profile}
            onCheckedChange={(checked) => set({ profile: checked })}
          />
          <Field label="Dump threads every (seconds)">
            <Input
              className="w-full text-right"
              type="number"
              min={0}
              max={LIMITS.dumpThreadsAfterMax}
              aria-label="Dump threads interval seconds, 0 means off"
              value={value.dumpThreadsAfter}
              onChange={(e) => set({ dumpThreadsAfter: num(e.target.value) })}
            />
          </Field>
        </div>
        <div className="mt-1.5 grid grid-cols-2 gap-4">
          <div>
            <label className="mb-1 block text-[13px] text-foreground" htmlFor="watch-write">
              Watch write (0 disables)
            </label>
            <Input
              id="watch-write"
              className="font-mono text-xs"
              placeholder="module.dll+0xRVA"
              maxLength={LIMITS.watchWrite}
              value={value.watchWrite}
              onChange={(e) => set({ watchWrite: e.target.value })}
            />
          </div>
          <div>
            <label className="mb-1 block text-[13px] text-foreground" htmlFor="trace-exec">
              Trace execution (0 disables)
            </label>
            <Input
              id="trace-exec"
              className="font-mono text-xs"
              placeholder="0xADDR"
              maxLength={LIMITS.traceExec}
              value={value.traceExec}
              onChange={(e) => set({ traceExec: e.target.value })}
            />
          </div>
        </div>
      </Section>
    </div>
  );
}
