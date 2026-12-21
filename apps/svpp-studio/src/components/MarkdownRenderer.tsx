// Zero-dependency GFM Markdown renderer tailored for SV++ svAgent:
// - Headings, paragraphs, bold, italic, inline code, bullet & numbered lists, GFM tables
// - Fenced SystemVerilog / code blocks with language pill & one-click Copy button
// - Interactive inline DV reference chips (`signal @ t=15`, `file.sv:18`, `t=62`)

import { Fragment, useEffect, useRef, useState, type ReactNode } from "react";

/** Props for {@link MarkdownRenderer}. */
export interface MarkdownRendererProps {
  text: string;
  knownSignals?: string[];
  onJumpSource?: (file: string, line: number) => void;
  onJumpSignalTime?: (signal: string | null, time: number) => void;
}

function CodeBlock({ lang, code }: { lang: string; code: string }) {
  const [copied, setCopied] = useState(false);
  const copyTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null);

  useEffect(() => {
    return () => {
      if (copyTimerRef.current !== null) {
        clearTimeout(copyTimerRef.current);
        copyTimerRef.current = null;
      }
    };
  }, []);

  const handleCopy = () => {
    try {
      void navigator.clipboard?.writeText(code);
    } catch {
      // Clipboard API may be absent in jsdom / restricted frames.
    }
    setCopied(true);
    if (copyTimerRef.current !== null) {
      clearTimeout(copyTimerRef.current);
    }
    copyTimerRef.current = setTimeout(() => {
      copyTimerRef.current = null;
      setCopied(false);
    }, 1400);
  };

  return (
    <div className="md-code-block" data-testid="md-code-block">
      <div className="md-code-head small">
        <span className="md-code-lang mono">{lang || "code"}</span>
        <button
          type="button"
          className="md-copy-btn mono"
          onClick={handleCopy}
          aria-label="Copy code"
        >
          {copied ? "Copied" : "Copy"}
        </button>
      </div>
      <pre className="md-code-pre mono">
        <code>{code}</code>
      </pre>
    </div>
  );
}

// Matches inline tokens:
// 1. **bold**
// 2. `inline code`
// 3. *italic*
// 4. signal @ t=123
// 5. path/file.sv:42 (or .v/.svh/.upf/.cpp/.hpp)
// 6. standalone t=123
const INLINE_RE =
  /(\*\*[^*\n]+\*\*|`[^`\n]+`|\*[^*\n]+\*|\b[A-Za-z_][A-Za-z0-9_.]*\s*@\s*t=\d+\b|\b[A-Za-z0-9_./-]+\.(?:sv|svh|v|vh|upf|cpp|hpp):\d+\b|\bt=\d+\b)/g;

function resolveSignalPath(leafOrPath: string, knownSignals: string[]): string {
  if (knownSignals.includes(leafOrPath)) return leafOrPath;
  const match = knownSignals.find(
    (s) => s === leafOrPath || s.endsWith(`.${leafOrPath}`),
  );
  return match ?? leafOrPath;
}

function renderInline(
  text: string,
  knownSignals: string[],
  onJumpSource?: (file: string, line: number) => void,
  onJumpSignalTime?: (signal: string | null, time: number) => void,
  keyPrefix = "in",
): ReactNode[] {
  const nodes: ReactNode[] = [];
  let lastIdx = 0;
  let match: RegExpExecArray | null;
  const re = new RegExp(INLINE_RE.source, "g");
  let partIdx = 0;

  while ((match = re.exec(text)) !== null) {
    if (match.index > lastIdx) {
      nodes.push(text.slice(lastIdx, match.index));
    }
    const tok = match[0];
    const key = `${keyPrefix}-${partIdx++}`;

    if (tok.startsWith("**") && tok.endsWith("**") && tok.length > 4) {
      const inner = tok.slice(2, -2);
      nodes.push(
        <strong key={key}>
          {renderInline(inner, knownSignals, onJumpSource, onJumpSignalTime, `${key}-b`)}
        </strong>,
      );
    } else if (tok.startsWith("`") && tok.endsWith("`") && tok.length > 2) {
      const inner = tok.slice(1, -1);
      const fileLoc = inner.match(/^([A-Za-z0-9_./-]+\.(?:sv|svh|v|vh|upf|cpp|hpp)):(\d+)$/);
      const sigTime = inner.match(/^([A-Za-z_][A-Za-z0-9_.]*)\s*@\s*t=(\d+)$/);
      if (fileLoc && onJumpSource) {
        const file = fileLoc[1];
        const line = Number(fileLoc[2]);
        nodes.push(
          <button
            key={key}
            type="button"
            className="dv-ref-chip dv-chip-file mono"
            data-testid="dv-file-chip"
            title={`Jump RTL Source to ${file}:${line}`}
            onClick={() => onJumpSource(file, line)}
          >
            {inner}
          </button>,
        );
      } else if (sigTime && onJumpSignalTime) {
        const sig = resolveSignalPath(sigTime[1], knownSignals);
        const t = Number(sigTime[2]);
        nodes.push(
          <button
            key={key}
            type="button"
            className="dv-ref-chip dv-chip-sig mono"
            data-testid="dv-signal-chip"
            title={`Jump Waveform C1 to ${sig} @ t=${t}`}
            onClick={() => onJumpSignalTime(sig, t)}
          >
            {inner}
          </button>,
        );
      } else {
        nodes.push(
          <code key={key} className="md-inline-code mono">
            {inner}
          </code>,
        );
      }
    } else if (tok.startsWith("*") && tok.endsWith("*") && tok.length > 2) {
      nodes.push(<em key={key}>{tok.slice(1, -1)}</em>);
    } else {
      const sigTime = tok.match(/^([A-Za-z_][A-Za-z0-9_.]*)\s*@\s*t=(\d+)$/);
      const fileLoc = tok.match(/^([A-Za-z0-9_./-]+\.(?:sv|svh|v|vh|upf|cpp|hpp)):(\d+)$/);
      const timeOnly = tok.match(/^t=(\d+)$/);
      if (sigTime && onJumpSignalTime) {
        const sig = resolveSignalPath(sigTime[1], knownSignals);
        const t = Number(sigTime[2]);
        nodes.push(
          <button
            key={key}
            type="button"
            className="dv-ref-chip dv-chip-sig mono"
            data-testid="dv-signal-chip"
            title={`Jump Waveform C1 to ${sig} @ t=${t}`}
            onClick={() => onJumpSignalTime(sig, t)}
          >
            {tok}
          </button>,
        );
      } else if (fileLoc && onJumpSource) {
        const file = fileLoc[1];
        const line = Number(fileLoc[2]);
        nodes.push(
          <button
            key={key}
            type="button"
            className="dv-ref-chip dv-chip-file mono"
            data-testid="dv-file-chip"
            title={`Jump RTL Source to ${file}:${line}`}
            onClick={() => onJumpSource(file, line)}
          >
            {tok}
          </button>,
        );
      } else if (timeOnly && onJumpSignalTime) {
        const t = Number(timeOnly[1]);
        nodes.push(
          <button
            key={key}
            type="button"
            className="dv-ref-chip dv-chip-time mono"
            data-testid="dv-time-chip"
            title={`Jump Waveform C1 to t=${t}`}
            onClick={() => onJumpSignalTime(null, t)}
          >
            {tok}
          </button>,
        );
      } else {
        nodes.push(tok);
      }
    }
    lastIdx = re.lastIndex;
  }

  if (lastIdx < text.length) {
    nodes.push(text.slice(lastIdx));
  }
  return nodes;
}

function splitTableRow(line: string): string[] {
  const trimmed = line.trim().replace(/^\|/, "").replace(/\|$/, "");
  return trimmed.split("|").map((c) => c.trim());
}

function isTableSeparator(line: string): boolean {
  const trimmed = line.trim();
  if (!trimmed.includes("|") && !trimmed.includes("-")) return false;
  return /^\|?\s*:?-{2,}:?\s*(\|\s*:?-{2,}:?\s*)+\|?$/.test(trimmed);
}

/**
 * Renders GFM markdown with fenced code copy buttons and clickable DV
 * reference chips (`file.sv:line`, `signal @ t=N`, `t=N`).
 */
export function MarkdownRenderer({
  text,
  knownSignals = [],
  onJumpSource,
  onJumpSignalTime,
}: MarkdownRendererProps) {
  const lines = text.replace(/\r\n/g, "\n").split("\n");
  const blocks: ReactNode[] = [];
  let i = 0;

  while (i < lines.length) {
    const line = lines[i];
    const trimmed = line.trim();

    if (!trimmed) {
      i += 1;
      continue;
    }

    // 1. Fenced code block
    if (trimmed.startsWith("```")) {
      const lang = trimmed.slice(3).trim();
      const codeLines: string[] = [];
      i += 1;
      while (i < lines.length && !lines[i].trim().startsWith("```")) {
        codeLines.push(lines[i]);
        i += 1;
      }
      if (i < lines.length) i += 1; // skip closing fence
      blocks.push(<CodeBlock key={`cb-${i}`} lang={lang} code={codeLines.join("\n")} />);
      continue;
    }

    // 2. Headings (# .. ####)
    const headingMatch = trimmed.match(/^(#{1,4})\s+(.+)$/);
    if (headingMatch) {
      const level = headingMatch[1].length;
      const content = renderInline(
        headingMatch[2],
        knownSignals,
        onJumpSource,
        onJumpSignalTime,
        `h-${i}`,
      );
      if (level === 1) {
        blocks.push(<h3 key={`h-${i}`} className="md-h1">{content}</h3>);
      } else if (level === 2) {
        blocks.push(<h4 key={`h-${i}`} className="md-h2">{content}</h4>);
      } else {
        blocks.push(<h5 key={`h-${i}`} className="md-h3">{content}</h5>);
      }
      i += 1;
      continue;
    }

    // 3. GFM Table
    if (trimmed.includes("|") && i + 1 < lines.length && isTableSeparator(lines[i + 1])) {
      const headers = splitTableRow(trimmed);
      i += 2;
      const rows: string[][] = [];
      while (i < lines.length && lines[i].trim().includes("|") && lines[i].trim() !== "") {
        rows.push(splitTableRow(lines[i]));
        i += 1;
      }
      blocks.push(
        <div key={`tbl-${i}`} className="md-table-wrap">
          <table className="md-table">
            <thead>
              <tr>
                {headers.map((h, hi) => (
                  <th key={hi}>
                    {renderInline(h, knownSignals, onJumpSource, onJumpSignalTime, `th-${i}-${hi}`)}
                  </th>
                ))}
              </tr>
            </thead>
            <tbody>
              {rows.map((row, ri) => (
                <tr key={ri}>
                  {headers.map((_, ci) => (
                    <td key={ci}>
                      {renderInline(
                        row[ci] ?? "",
                        knownSignals,
                        onJumpSource,
                        onJumpSignalTime,
                        `td-${i}-${ri}-${ci}`,
                      )}
                    </td>
                  ))}
                </tr>
              ))}
            </tbody>
          </table>
        </div>,
      );
      continue;
    }

    // 4. Unordered list (- or * item)
    if (/^[-*+]\s+/.test(trimmed)) {
      const items: string[] = [];
      while (i < lines.length && /^[-*+]\s+/.test(lines[i].trim())) {
        items.push(lines[i].trim().replace(/^[-*+]\s+/, ""));
        i += 1;
      }
      blocks.push(
        <ul key={`ul-${i}`} className="md-list">
          {items.map((item, idx) => (
            <li key={idx}>
              {renderInline(item, knownSignals, onJumpSource, onJumpSignalTime, `uli-${i}-${idx}`)}
            </li>
          ))}
        </ul>,
      );
      continue;
    }

    // 5. Ordered list (1. item)
    if (/^\d+\.\s+/.test(trimmed)) {
      const items: string[] = [];
      while (i < lines.length && /^\d+\.\s+/.test(lines[i].trim())) {
        items.push(lines[i].trim().replace(/^\d+\.\s+/, ""));
        i += 1;
      }
      blocks.push(
        <ol key={`ol-${i}`} className="md-list md-olist">
          {items.map((item, idx) => (
            <li key={idx}>
              {renderInline(item, knownSignals, onJumpSource, onJumpSignalTime, `oli-${i}-${idx}`)}
            </li>
          ))}
        </ol>,
      );
      continue;
    }

    // 6. Paragraph (accumulate consecutive plain lines)
    const paraLines: string[] = [];
    while (
      i < lines.length &&
      lines[i].trim() !== "" &&
      !lines[i].trim().startsWith("```") &&
      !/^#{1,4}\s+/.test(lines[i].trim()) &&
      !/^[-*+]\s+/.test(lines[i].trim()) &&
      !/^\d+\.\s+/.test(lines[i].trim()) &&
      !(lines[i].trim().includes("|") && i + 1 < lines.length && isTableSeparator(lines[i + 1]))
    ) {
      paraLines.push(lines[i]);
      i += 1;
    }
    blocks.push(
      <p key={`p-${i}`} className="md-p">
        {paraLines.map((pl, pi) => (
          <Fragment key={pi}>
            {pi > 0 && <br />}
            {renderInline(pl, knownSignals, onJumpSource, onJumpSignalTime, `p-${i}-${pi}`)}
          </Fragment>
        ))}
      </p>,
    );
  }

  return <div className="md-body">{blocks}</div>;
}
