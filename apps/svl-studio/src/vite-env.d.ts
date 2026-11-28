/// <reference types="vite/client" />

declare global {
  interface Window {
    __SVL_MCP_APP__?: boolean;
    __TAURI_INTERNALS__?: unknown;
  }
}

export {};
