/// <reference types="vite/client" />

declare global {
  interface Window {
    __SVRUN_MCP_APP__?: boolean;
    __TAURI_INTERNALS__?: unknown;
  }
}

export {};
