import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import tailwindcss from "@tailwindcss/vite";

export default defineConfig({
  base: "/console/",
  plugins: [react(), tailwindcss()],
  resolve: {
    alias: [
      { find: /^react$/, replacement: "preact/compat" },
      { find: /^react-dom\/client$/, replacement: "preact/compat/client" },
      { find: /^react-dom$/, replacement: "preact/compat" },
      { find: /^react\/jsx-runtime$/, replacement: "preact/jsx-runtime" },
      { find: /^react\/jsx-dev-runtime$/, replacement: "preact/jsx-dev-runtime" },
    ],
  },
  build: {
    outDir: process.env.AGENT_HUB_FRONTEND_OUTDIR ?? "dist",
    emptyOutDir: true,
    sourcemap: false,
    rollupOptions: {
      output: {
        entryFileNames: "assets/app.js",
        chunkFileNames: "assets/[name].js",
        manualChunks(id) {
          const normalized = id.replace(/\\/g, "/");
          if (normalized.includes("/node_modules/")) {
            return "vendor";
          }
          if (normalized.includes("/src/pages/")) {
            if (normalized.endsWith("/SessionsPage.tsx")) {
              return "pages-sessions";
            }
            if (
              normalized.endsWith("/TasksPage.tsx") ||
              normalized.endsWith("/ApprovalsPage.tsx") ||
              normalized.endsWith("/CheckpointsPage.tsx") ||
              normalized.endsWith("/AlertsPage.tsx")
            ) {
              return "pages-ops";
            }
            return "pages-views";
          }
          if (
            normalized.includes("/src/") &&
            !normalized.endsWith("/src/App.tsx") &&
            !normalized.endsWith("/src/main.tsx")
          ) {
            return "shared";
          }
          return undefined;
        },
        assetFileNames: (assetInfo) => {
          if (assetInfo.names.some((name) => name.endsWith(".css"))) {
            return "assets/app.css";
          }
          return "assets/[name][extname]";
        },
      },
    },
  },
});
