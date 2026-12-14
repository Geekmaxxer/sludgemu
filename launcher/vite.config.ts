import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import tailwindcss from "@tailwindcss/vite";
import { fileURLToPath } from "node:url";

// Tauri serves this build from its custom protocol; keep chunking deterministic
// and let scripts/check-bundle.mjs enforce the size budget after every build.
export default defineConfig({
  plugins: [react(), tailwindcss()],
  resolve: {
    alias: {
      "@": fileURLToPath(new URL("./src", import.meta.url)),
    },
  },
  clearScreen: false,
  server: {
    port: 5173,
    strictPort: true,
  },
  build: {
    target: "es2022",
    sourcemap: false,
    chunkSizeWarningLimit: 600,
    rollupOptions: {
      output: {
        // Rolldown (Vite 8) takes the function form of manualChunks.
        manualChunks(id: string) {
          if (id.includes("node_modules/motion")) return "motion";
          if (id.includes("node_modules/react-dom") || id.includes("node_modules/react/")) return "vendor";
          return undefined;
        },
      },
    },
  },
});
