import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import { viteSingleFile } from "vite-plugin-singlefile";

// Builds a single self-contained SEP-1865 MCP App HTML document
// (`ui://svl/workbench.html`, `text/html;profile=mcp-app`) in `dist-mcp-app/index.html`.
export default defineConfig({
  plugins: [
    {
      name: "svl-mcp-app-flag",
      transformIndexHtml(html) {
        return html
          .replace('<link rel="icon" type="image/svg+xml" href="/logo.svg" />', "")
          .replace(
            "<head>",
            "<head><script>window.__SVL_MCP_APP__ = true;</script>",
          );
      },
    },
    react(),
    viteSingleFile(),
  ],
  clearScreen: false,
  build: {
    target: "es2021",
    outDir: "dist-mcp-app",
    assetsInlineLimit: 100_000_000,
    cssCodeSplit: false,
  },
});
