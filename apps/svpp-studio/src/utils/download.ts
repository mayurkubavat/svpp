/**
 * Browser / `--web` Blob download helper.
 *
 * Defers `URL.revokeObjectURL` so Safari and WebKit finish consuming the
 * object URL before revocation. Native desktop builds (`WKWebView` / `WebKitGTK`)
 * route file exports through native save-panel RPCs instead of calling this helper.
 */

const BLOB_REVOKE_DELAY_MS = 1000;

/**
 * Triggers a browser download for an in-memory text payload using a temporary
 * Blob object URL and deferred revocation.
 *
 * @param content - UTF-8 text payload to download.
 * @param filename - Suggested download filename (e.g. `"waveform.svppw"`).
 * @param mimeType - MIME type passed to the `Blob` constructor.
 * @returns `true` if the anchor download was initiated, `false` in unsupported environments.
 */
export function downloadBlobFile(
  content: string,
  filename: string,
  mimeType: string,
): boolean {
  if (
    typeof window === "undefined" ||
    typeof document === "undefined" ||
    typeof Blob === "undefined" ||
    typeof URL === "undefined" ||
    typeof URL.createObjectURL !== "function"
  ) {
    return false;
  }
  try {
    const blob = new Blob([content], { type: mimeType });
    const url = URL.createObjectURL(blob);
    try {
      const a = document.createElement("a");
      a.href = url;
      a.download = filename;
      document.body?.appendChild(a);
      try {
        a.click();
      } finally {
        a.remove();
      }
    } finally {
      setTimeout(() => {
        try {
          URL.revokeObjectURL(url);
        } catch {
          // Ignore revocation failures in restricted or torn-down environments.
        }
      }, BLOB_REVOKE_DELAY_MS);
    }
    return true;
  } catch {
    return false;
  }
}
