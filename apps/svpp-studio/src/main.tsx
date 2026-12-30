import { Component, type ErrorInfo, type ReactNode, StrictMode } from "react";
import { createRoot } from "react-dom/client";
import "@silicon/workbench-kit/tokens.css";
import "@silicon/workbench-kit/workbench.css";
import "./styles.css";
import { App } from "./App";

interface ErrorBoundaryState {
  error: Error | null;
}

class StudioErrorBoundary extends Component<{ children: ReactNode }, ErrorBoundaryState> {
  state: ErrorBoundaryState = { error: null };

  static getDerivedStateFromError(error: Error): ErrorBoundaryState {
    return { error };
  }

  componentDidCatch(error: Error, info: ErrorInfo) {
    console.error("SV++ render error:", error, info);
  }

  render() {
    if (this.state.error) {
      return (
        <div
          style={{
            padding: 24,
            fontFamily: "var(--font-ui, -apple-system, sans-serif)",
            background: "var(--bg, #ffffff)",
            color: "var(--text, #1d1d1f)",
            height: "100%",
          }}
        >
          <h2 style={{ margin: "0 0 8px", color: "var(--accent, #ff3b30)" }}>
            SV++ recovered from a render error
          </h2>
          <pre
            style={{
              padding: 12,
              borderRadius: 6,
              background: "var(--surface-2, #f5f5f7)",
              border: "1px solid var(--border, #e5e5ea)",
              overflow: "auto",
            }}
          >
            {this.state.error.message}
          </pre>
          <button
            type="button"
            style={{
              marginTop: 12,
              padding: "6px 12px",
              borderRadius: 6,
              border: "1px solid var(--border-strong, #d1d1d6)",
              background: "var(--surface, #ffffff)",
              cursor: "pointer",
            }}
            onClick={() => this.setState({ error: null })}
          >
            Retry Render
          </button>
        </div>
      );
    }
    return this.props.children;
  }
}

const root = document.getElementById("root");
if (root) {
  createRoot(root).render(
    <StrictMode>
      <StudioErrorBoundary>
        <App />
      </StudioErrorBoundary>
    </StrictMode>,
  );
}
