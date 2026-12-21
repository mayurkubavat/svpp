// SEP-1865 MCP App host bridge (`ui://svpp/workbench.html`).
// Uses `@modelcontextprotocol/ext-apps` when running inside an MCP App iframe
// (or `?mcpApp=1`) to synchronize host theme/CSS variables, invoke `sv++ mcp`
// tools over postMessage, and push context summaries via `updateModelContext`.

import {
  App,
  applyDocumentTheme,
  applyHostStyleVariables,
} from "@modelcontextprotocol/ext-apps";

/** `true` when the workbench is embedded inside a SEP-1865 MCP App host iframe. */
export const isMcpAppSurface: boolean = (() => {
  if (typeof window === "undefined") return false;
  if ("__TAURI_INTERNALS__" in window) return false;
  const q = new URLSearchParams(window.location.search);
  if (q.get("mcpApp") === "1") return true;
  if (window.__SVPP_MCP_APP__) return true;
  return false;
})();

class SvppMcpAppBridge {
  private app: App | null = null;
  private connected = false;
  private connecting: Promise<App | null> | null = null;
  private toolResultListeners = new Set<(structured: Record<string, unknown>) => void>();

  async ensureConnected(): Promise<App | null> {
    if (!isMcpAppSurface) return null;
    if (this.connected && this.app) return this.app;
    if (this.connecting) return this.connecting;

    this.connecting = (async () => {
      try {
        const app = new App({ name: "SV++", version: "0.8.0" }, {});
        app.ontoolresult = (result) => {
          const sc = (result as { structuredContent?: Record<string, unknown> }).structuredContent;
          if (sc) {
            for (const cb of this.toolResultListeners) cb(sc);
          }
        };
        app.onhostcontextchanged = (ctx) => {
          if (ctx.theme) {
            applyDocumentTheme(ctx.theme);
            document.documentElement.dataset.theme = ctx.theme;
          }
          if (ctx.styles?.variables) {
            applyHostStyleVariables(ctx.styles.variables);
          }
        };
        await app.connect();
        this.app = app;
        this.connected = true;
        const ctx = app.getHostContext();
        if (ctx?.theme) {
          applyDocumentTheme(ctx.theme);
          document.documentElement.dataset.theme = ctx.theme;
        }
        if (ctx?.styles?.variables) {
          applyHostStyleVariables(ctx.styles.variables);
        }
        return app;
      } catch {
        return null;
      } finally {
        this.connecting = null;
      }
    })();

    return this.connecting;
  }

  onToolResult(cb: (structured: Record<string, unknown>) => void): () => void {
    this.toolResultListeners.add(cb);
    void this.ensureConnected();
    return () => {
      this.toolResultListeners.delete(cb);
    };
  }

  async callTool<T = Record<string, unknown>>(
    name: string,
    args: Record<string, unknown> = {},
  ): Promise<T> {
    const app = await this.ensureConnected();
    if (!app) throw new Error("MCP App host is not connected");
    const res = await app.callServerTool({ name, arguments: args });
    const sc = res as {
      structuredContent?: unknown;
      isError?: boolean;
      content?: { type?: string; text?: string }[];
    };
    if (sc.isError) {
      const msg = sc.content?.find((c) => c.type === "text")?.text ?? `${name} failed`;
      throw new Error(msg);
    }
    if (sc.structuredContent !== undefined) return sc.structuredContent as T;
    const raw = sc.content?.find((c) => c.type === "text")?.text;
    return (raw ? JSON.parse(raw) : {}) as T;
  }

  async attachContext(summaryText: string): Promise<boolean> {
    const app = await this.ensureConnected();
    if (!app) return false;
    const caps = app.getHostCapabilities();
    if (!caps?.updateModelContext) return false;
    try {
      await app.updateModelContext({
        content: summaryText ? [{ type: "text", text: summaryText }] : [],
      });
      return true;
    } catch {
      return false;
    }
  }
}

/** Singleton SEP-1865 MCP App bridge connecting the embedded workbench to its host. */
export const mcpBridge = new SvppMcpAppBridge();
