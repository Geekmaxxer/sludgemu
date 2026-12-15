# Third-party notices for the shipped launcher

This file ships in assets/licenses/ inside every package produced by
scripts/package.ps1, next to the generated
launcher-dependency-inventory.txt (every npm and Rust crate, at the
exact pinned version from package-lock.json / Cargo.lock, with the
license identifier recorded in the lockfile). License texts live with
each upstream project at the pinned version.

## Direct frontend dependencies (package.json, exact-pinned)

- react, react-dom — MIT
- @tauri-apps/api — MIT OR Apache-2.0
- motion — MIT
- lucide-react — ISC
- @radix-ui/react-slot, @radix-ui/react-dialog, @radix-ui/react-select,
  @radix-ui/react-switch — MIT
- class-variance-authority, clsx, tailwind-merge — MIT

Build-time only: vite, @vitejs/plugin-react, @tailwindcss/vite,
tailwindcss, typescript, vitest, @types/*, @tauri-apps/cli — MIT
(typescript itself is Apache-2.0). Build tools are not redistributed in
the launcher binary beyond their compiled output, if any.

## UI components (shadcn/ui)

src/components/ui/button.tsx, input.tsx, select.tsx, switch.tsx
and dialog.tsx are copied verbatim from the shadcn/ui registry
(new-york style, ui.shadcn.com/r/styles/new-york/) on 2026-12-14.
shadcn/ui is MIT licensed. No local modifications beyond living in this
repository at the registry's expected paths.

## Direct Rust dependencies (Cargo.toml, exact-pinned)

- tauri, tauri-build — MIT OR Apache-2.0
- serde, serde_json — MIT OR Apache-2.0
- rfd — MIT

## Fonts

Inter is licensed under the SIL Open Font License 1.1; see
assets/fonts/LICENSE.txt in the package (also shipped as
assets/licenses/Inter-LICENSE.txt). The launcher UI embeds WOFF2
instances (weights 400/500/600) generated from the official Inter
variable font with fonttools; the package additionally ships the whole
runtime assets/fonts directory (TTF files) verbatim for the native
overlay.

## App icon and logo

The application icon set (16/32/64/128 px) and the titlebar logo are the
project-supplied sludgemu16.png / sludgemu32.png / sludgemu64.png /
sludgemu128.png files kept in the shared `assets/icons/` directory at
the repository root (the titlebar logo is the supplied 128 px PNG).
The launcher build references them in place; `src-tauri/icons/icon.ico`
is generated from the supplied 16 and 32 px PNGs.

## Runtime binaries redistributed in the package

- sludgemu.exe and the sludgemu runtime — see LICENSE-sludgemu.txt and
  THIRD_PARTY.md in this folder (repo-root notices).
- D3D12 Agility SDK (D3D12/D3D12Core.dll, d3d12SDKLayers.dll),
  DirectStorage (dstorage.dll, dstoragecore.dll), DXC (dxcompiler.dll,
  dxil.dll) and FidelityFX (amd_fidelityfx_*_dx12.dll) — Microsoft / AMD
  redistributables under their respective licenses; see THIRD_PARTY.md.
- Dear ImGui and ImPlot licenses ship in assets/licenses/
  (imgui-LICENSE.txt, implot-LICENSE.txt) from the runtime output.
- No Streamline (sl*.dll) files are redistributed by the packaging
  script.
- Tauri's WebView2 platform uses the Evergreen WebView2 Runtime
  installed on the target machine; it is not redistributed here.
