//! Pure-`std` HTTP/1.1 client over [`std::net::TcpStream`] and Ollama endpoint URL parser.

use std::io::{ErrorKind, Read, Write};
use std::net::{SocketAddr, TcpStream, ToSocketAddrs};
use std::time::Duration;

use serde_json::Value;

use crate::error::{AiError, AiResult};

/// Default Ollama TCP port.
pub const DEFAULT_OLLAMA_PORT: u16 = 11434;
/// Default Ollama HTTP endpoint URL.
pub const DEFAULT_OLLAMA_URL: &str = "http://localhost:11434";
/// Maximum allowed HTTP response header size (64 KiB).
pub const MAX_HTTP_HEADER_BYTES: usize = 64 * 1024;
/// Maximum allowed HTTP response body size (16 MiB).
pub const MAX_HTTP_BODY_BYTES: usize = 16 * 1024 * 1024;

/// Socket timeout configuration for pure-`std` HTTP/1.1 calls.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HttpTimeouts {
    /// TCP connection timeout.
    pub connect: Duration,
    /// Socket read timeout.
    pub read: Duration,
    /// Socket write timeout.
    pub write: Duration,
}

impl Default for HttpTimeouts {
    fn default() -> Self {
        Self {
            connect: Duration::from_secs(5),
            read: Duration::from_secs(120),
            write: Duration::from_secs(15),
        }
    }
}

/// Parsed HTTP/1.1 Ollama endpoint supporting IPv4, IPv6, bare `host[:port]`, and path prefixes.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OllamaEndpoint {
    /// Target hostname or literal IP address (without brackets).
    pub host: String,
    /// Target TCP port (defaults to `11434`).
    pub port: u16,
    /// Normalized path prefix (empty or starting with `/`, never trailing `/`).
    pub path_prefix: String,
}

impl OllamaEndpoint {
    /// Parses an Ollama URL or `OLLAMA_HOST` specification.
    ///
    /// Accepts:
    /// - `http://localhost:11434`
    /// - `http://127.0.0.1:11434/prefix`
    /// - `http://[::1]:11434` or `http://[::1]`
    /// - Bare `host:port`, `host`, `[::1]:11434`, `[::1]`, `::1`
    ///
    /// Rejects `https://` with a clear diagnostic explaining the zero-TLS pure-`std` constraint.
    pub fn parse(raw: &str) -> AiResult<Self> {
        let trimmed = raw.trim();
        if trimmed.is_empty() {
            return Err(AiError::InvalidEndpoint(
                "endpoint URL must not be empty".to_string(),
            ));
        }
        if trimmed.chars().any(char::is_whitespace) {
            return Err(AiError::InvalidEndpoint(format!(
                "endpoint URL '{trimmed}' must not contain whitespace"
            )));
        }

        let rest = if let Some((scheme, after)) = trimmed.split_once("://") {
            let scheme_lower = scheme.to_ascii_lowercase();
            if scheme_lower == "https" {
                return Err(AiError::InvalidEndpoint(format!(
                    "HTTPS endpoint '{trimmed}' is not supported by pure-std HTTP/1.1 `svrun-ai` (no TLS dependency); use `http://...` or terminate TLS at a local proxy"
                )));
            }
            if scheme_lower != "http" {
                return Err(AiError::InvalidEndpoint(format!(
                    "unsupported URL scheme '{scheme}' in '{trimmed}' (expected `http://`)"
                )));
            }
            after
        } else {
            trimmed
        };

        let (authority, raw_path) = match rest.find(['/', '?', '#']) {
            Some(idx) => {
                let (auth, tail) = rest.split_at(idx);
                if tail.starts_with('?') || tail.starts_with('#') {
                    return Err(AiError::InvalidEndpoint(format!(
                        "query strings or fragments are not supported in endpoint '{trimmed}'"
                    )));
                }
                if tail.contains(['?', '#']) {
                    return Err(AiError::InvalidEndpoint(format!(
                        "query strings or fragments are not supported in endpoint '{trimmed}'"
                    )));
                }
                (auth, tail)
            }
            None => (rest, ""),
        };

        if authority.is_empty() {
            return Err(AiError::InvalidEndpoint(format!(
                "missing host in endpoint '{trimmed}'"
            )));
        }
        if authority.contains('@') {
            return Err(AiError::InvalidEndpoint(format!(
                "userinfo (`user@`) is not supported in endpoint '{trimmed}'"
            )));
        }

        let (host, port) = parse_authority(authority, trimmed)?;
        let path_prefix = normalize_path_prefix(raw_path);
        Ok(Self {
            host,
            port,
            path_prefix,
        })
    }

    /// Formats the HTTP `Host` header value (`[ipv6]:port` or `host:port`).
    #[must_use]
    pub fn host_header(&self) -> String {
        if self.host.contains(':') {
            format!("[{}]:{}", self.host, self.port)
        } else {
            format!("{}:{}", self.host, self.port)
        }
    }

    /// Formats the canonical normalized HTTP base URL.
    #[must_use]
    pub fn base_url(&self) -> String {
        format!("http://{}{}", self.host_header(), self.path_prefix)
    }

    /// Joins an API route (e.g. `"/api/tags"`) onto `self.path_prefix`.
    #[must_use]
    pub fn request_target(&self, api_path: &str) -> String {
        let suffix = if api_path.starts_with('/') {
            api_path.to_string()
        } else {
            format!("/{api_path}")
        };
        if self.path_prefix.is_empty() {
            suffix
        } else {
            format!("{}{}", self.path_prefix, suffix)
        }
    }

    /// Resolves socket addresses for `(host, port)`.
    pub fn resolve_addrs(&self) -> AiResult<Vec<SocketAddr>> {
        let addrs: Vec<SocketAddr> = (self.host.as_str(), self.port)
            .to_socket_addrs()
            .map_err(|source| AiError::Transport {
                context: format!("failed to resolve Ollama host '{}'", self.host_header()),
                source,
            })?
            .collect();
        if addrs.is_empty() {
            return Err(AiError::InvalidEndpoint(format!(
                "no socket addresses resolved for '{}'",
                self.host_header()
            )));
        }
        Ok(addrs)
    }
}

fn parse_authority(authority: &str, original: &str) -> AiResult<(String, u16)> {
    if let Some(after_open) = authority.strip_prefix('[') {
        let Some((ipv6, remainder)) = after_open.split_once(']') else {
            return Err(AiError::InvalidEndpoint(format!(
                "unclosed IPv6 bracket in '{original}'"
            )));
        };
        if ipv6.is_empty() {
            return Err(AiError::InvalidEndpoint(format!(
                "empty IPv6 host in '{original}'"
            )));
        }
        let port = if remainder.is_empty() {
            DEFAULT_OLLAMA_PORT
        } else if let Some(port_str) = remainder.strip_prefix(':') {
            parse_port(port_str, original)?
        } else {
            return Err(AiError::InvalidEndpoint(format!(
                "invalid authority '{authority}' in '{original}'"
            )));
        };
        return Ok((ipv6.to_string(), port));
    }

    // Bare unbracketed IPv6 literal (e.g., `::1` or `fe80::1`).
    if authority.matches(':').count() > 1 {
        return Ok((authority.to_string(), DEFAULT_OLLAMA_PORT));
    }

    if let Some((host, port_str)) = authority.split_once(':') {
        if host.is_empty() {
            return Err(AiError::InvalidEndpoint(format!(
                "empty host in '{original}'"
            )));
        }
        let port = parse_port(port_str, original)?;
        Ok((host.to_string(), port))
    } else {
        Ok((authority.to_string(), DEFAULT_OLLAMA_PORT))
    }
}

fn parse_port(port_str: &str, original: &str) -> AiResult<u16> {
    if port_str.is_empty() {
        return Err(AiError::InvalidEndpoint(format!(
            "empty port number in '{original}'"
        )));
    }
    let port = port_str.parse::<u16>().map_err(|_| {
        AiError::InvalidEndpoint(format!("invalid port '{port_str}' in '{original}'"))
    })?;
    if port == 0 {
        return Err(AiError::InvalidEndpoint(format!(
            "port must be non-zero in '{original}'"
        )));
    }
    Ok(port)
}

fn normalize_path_prefix(raw_path: &str) -> String {
    let trimmed = raw_path.trim_end_matches('/');
    if trimmed.is_empty() {
        String::new()
    } else if trimmed.starts_with('/') {
        trimmed.to_string()
    } else {
        format!("/{trimmed}")
    }
}

/// Raw HTTP/1.1 response received over [`TcpStream`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HttpResponse {
    /// HTTP status code (e.g. `200`, `404`, `500`).
    pub status: u16,
    /// `Content-Type` header value, if present.
    pub content_type: Option<String>,
    /// Decoded response body bytes.
    pub body: Vec<u8>,
}

/// Sends a synchronous HTTP/1.1 `GET` or `POST` request over [`TcpStream`].
pub fn http_request(
    endpoint: &OllamaEndpoint,
    method: &str,
    api_path: &str,
    body: Option<&[u8]>,
    timeouts: HttpTimeouts,
) -> AiResult<HttpResponse> {
    let addrs = endpoint.resolve_addrs()?;
    let mut stream = connect_any(&addrs, endpoint, timeouts.connect)?;
    stream
        .set_read_timeout(Some(timeouts.read))
        .map_err(|source| AiError::Transport {
            context: "failed to set read timeout".to_string(),
            source,
        })?;
    stream
        .set_write_timeout(Some(timeouts.write))
        .map_err(|source| AiError::Transport {
            context: "failed to set write timeout".to_string(),
            source,
        })?;
    let _ = stream.set_nodelay(true);

    let target = endpoint.request_target(api_path);
    let payload = body.unwrap_or(&[]);
    let mut header = String::with_capacity(256);
    header.push_str(method);
    header.push(' ');
    header.push_str(&target);
    header.push_str(" HTTP/1.1\r\nHost: ");
    header.push_str(&endpoint.host_header());
    header.push_str("\r\nUser-Agent: svrun-ai/");
    header.push_str(env!("CARGO_PKG_VERSION"));
    header.push_str("\r\nAccept: application/json\r\n");
    if body.is_some() {
        header.push_str("Content-Type: application/json\r\nContent-Length: ");
        header.push_str(&payload.len().to_string());
        header.push_str("\r\n");
    }
    header.push_str("Connection: close\r\n\r\n");

    stream
        .write_all(header.as_bytes())
        .map_err(|source| AiError::Transport {
            context: format!(
                "failed sending HTTP request headers to {}",
                endpoint.base_url()
            ),
            source,
        })?;
    if !payload.is_empty() {
        stream
            .write_all(payload)
            .map_err(|source| AiError::Transport {
                context: format!(
                    "failed sending HTTP request body to {}",
                    endpoint.base_url()
                ),
                source,
            })?;
    }
    stream.flush().map_err(|source| AiError::Transport {
        context: format!("failed flushing HTTP request to {}", endpoint.base_url()),
        source,
    })?;

    read_http_response(&mut stream, endpoint)
}

fn connect_any(
    addrs: &[SocketAddr],
    endpoint: &OllamaEndpoint,
    timeout: Duration,
) -> AiResult<TcpStream> {
    let mut last_err: Option<std::io::Error> = None;
    for addr in addrs {
        match TcpStream::connect_timeout(addr, timeout) {
            Ok(stream) => return Ok(stream),
            Err(err) => last_err = Some(err),
        }
    }
    let source = last_err.unwrap_or_else(|| {
        std::io::Error::new(
            ErrorKind::AddrNotAvailable,
            "no socket address could be connected",
        )
    });
    Err(AiError::Transport {
        context: format!("failed to connect to Ollama at {}", endpoint.base_url()),
        source,
    })
}

#[derive(Debug)]
struct ParsedHeaders {
    status: u16,
    content_length: Option<usize>,
    is_chunked: bool,
    content_type: Option<String>,
}

fn read_http_response(stream: &mut TcpStream, endpoint: &OllamaEndpoint) -> AiResult<HttpResponse> {
    let mut raw = Vec::with_capacity(4096);
    let mut chunk = [0u8; 4096];

    let (header_end, delim_len) = loop {
        if let Some((pos, dlen)) = find_header_end(&raw) {
            break (pos, dlen);
        }
        if raw.len() >= MAX_HTTP_HEADER_BYTES {
            return Err(AiError::Protocol(format!(
                "HTTP response headers exceeded {MAX_HTTP_HEADER_BYTES} bytes"
            )));
        }
        let n = read_retry(stream, &mut chunk, endpoint)?;
        if n == 0 {
            return Err(AiError::Protocol(
                "unexpected EOF while reading HTTP response headers".to_string(),
            ));
        }
        raw.extend_from_slice(&chunk[..n]);
    };

    let header_bytes = &raw[..header_end];
    let headers = parse_headers(header_bytes)?;
    let mut body_buf = raw[header_end + delim_len..].to_vec();

    let body = if headers.is_chunked {
        decode_chunked_stream(stream, &mut body_buf, endpoint)?
    } else if let Some(expected_len) = headers.content_length {
        if expected_len > MAX_HTTP_BODY_BYTES {
            return Err(AiError::Protocol(format!(
                "HTTP Content-Length {expected_len} exceeds limit {MAX_HTTP_BODY_BYTES}"
            )));
        }
        while body_buf.len() < expected_len {
            let n = read_retry(stream, &mut chunk, endpoint)?;
            if n == 0 {
                return Err(AiError::Protocol(format!(
                    "truncated HTTP body: expected {expected_len} bytes, got {}",
                    body_buf.len()
                )));
            }
            body_buf.extend_from_slice(&chunk[..n]);
        }
        body_buf.truncate(expected_len);
        body_buf
    } else {
        loop {
            if body_buf.len() > MAX_HTTP_BODY_BYTES {
                return Err(AiError::Protocol(format!(
                    "HTTP response body exceeded {MAX_HTTP_BODY_BYTES} bytes"
                )));
            }
            let n = read_retry(stream, &mut chunk, endpoint)?;
            if n == 0 {
                break;
            }
            body_buf.extend_from_slice(&chunk[..n]);
        }
        body_buf
    };

    Ok(HttpResponse {
        status: headers.status,
        content_type: headers.content_type,
        body,
    })
}

fn read_retry(
    stream: &mut TcpStream,
    buf: &mut [u8],
    endpoint: &OllamaEndpoint,
) -> AiResult<usize> {
    loop {
        match stream.read(buf) {
            Ok(n) => return Ok(n),
            Err(err) if err.kind() == ErrorKind::Interrupted => {}
            Err(source) => {
                return Err(AiError::Transport {
                    context: format!("HTTP read failed from {}", endpoint.base_url()),
                    source,
                });
            }
        }
    }
}

fn find_header_end(buf: &[u8]) -> Option<(usize, usize)> {
    let crlf = buf
        .windows(4)
        .position(|win| win == b"\r\n\r\n")
        .map(|idx| (idx, 4));
    let lf = buf
        .windows(2)
        .position(|win| win == b"\n\n")
        .map(|idx| (idx, 2));
    [crlf, lf].into_iter().flatten().min_by_key(|&(idx, _)| idx)
}

fn parse_headers(header_bytes: &[u8]) -> AiResult<ParsedHeaders> {
    let header_text = std::str::from_utf8(header_bytes)
        .map_err(|_| AiError::Protocol("HTTP response headers are not valid UTF-8".to_string()))?;
    let mut lines = header_text.split('\n').map(|l| l.trim_end_matches('\r'));
    let status_line = lines
        .next()
        .ok_or_else(|| AiError::Protocol("missing HTTP status line".to_string()))?;

    let mut parts = status_line.split_whitespace();
    let proto = parts
        .next()
        .ok_or_else(|| AiError::Protocol(format!("invalid status line '{status_line}'")))?;
    if !proto.starts_with("HTTP/1.") {
        return Err(AiError::Protocol(format!(
            "unsupported HTTP protocol version in '{status_line}'"
        )));
    }
    let status_str = parts
        .next()
        .ok_or_else(|| AiError::Protocol(format!("missing status code in '{status_line}'")))?;
    let status = status_str
        .parse::<u16>()
        .map_err(|_| AiError::Protocol(format!("invalid HTTP status code '{status_str}'")))?;

    let mut content_length = None;
    let mut is_chunked = false;
    let mut content_type = None;

    for line in lines {
        if line.is_empty() {
            continue;
        }
        let Some((name, val)) = line.split_once(':') else {
            continue;
        };
        let key = name.trim().to_ascii_lowercase();
        let value = val.trim();
        match key.as_str() {
            "content-length" => {
                let parsed = value.parse::<usize>().map_err(|_| {
                    AiError::Protocol(format!("invalid Content-Length header '{value}'"))
                })?;
                content_length = Some(parsed);
            }
            "transfer-encoding" => {
                if value
                    .split(',')
                    .any(|token| token.trim().eq_ignore_ascii_case("chunked"))
                {
                    is_chunked = true;
                }
            }
            "content-type" => {
                content_type = Some(value.to_string());
            }
            _ => {}
        }
    }

    Ok(ParsedHeaders {
        status,
        content_length,
        is_chunked,
        content_type,
    })
}

fn decode_chunked_stream(
    stream: &mut TcpStream,
    buf: &mut Vec<u8>,
    endpoint: &OllamaEndpoint,
) -> AiResult<Vec<u8>> {
    let mut out = Vec::new();
    let mut cursor = 0usize;
    let mut scratch = [0u8; 4096];

    loop {
        let line_end = loop {
            if let Some(rel) = find_crlf(&buf[cursor..]) {
                break cursor + rel;
            }
            if buf.len() - cursor > 8192 {
                return Err(AiError::Protocol(
                    "chunked encoding size line exceeded 8 KiB".to_string(),
                ));
            }
            let n = read_retry(stream, &mut scratch, endpoint)?;
            if n == 0 {
                return Err(AiError::Protocol(
                    "unexpected EOF while reading HTTP chunk size".to_string(),
                ));
            }
            buf.extend_from_slice(&scratch[..n]);
        };

        let size_line = std::str::from_utf8(&buf[cursor..line_end])
            .map_err(|_| AiError::Protocol("invalid UTF-8 in HTTP chunk size line".to_string()))?;
        let hex_part = size_line.split(';').next().unwrap_or("").trim();
        if hex_part.is_empty() {
            return Err(AiError::Protocol(
                "empty HTTP chunk size in chunked body".to_string(),
            ));
        }
        let chunk_len = usize::from_str_radix(hex_part, 16)
            .map_err(|_| AiError::Protocol(format!("invalid HTTP chunk size '{hex_part}'")))?;
        cursor = line_end + 2;

        if chunk_len == 0 {
            // Consume trailing header lines until empty CRLF line (or EOF if peer closes early),
            // bounding cumulative trailer bytes to MAX_HTTP_HEADER_BYTES.
            let trailer_start = cursor;
            loop {
                if let Some(rel) = find_crlf(&buf[cursor..]) {
                    let next_cursor = cursor + rel + 2;
                    if next_cursor - trailer_start > MAX_HTTP_HEADER_BYTES {
                        return Err(AiError::Protocol(format!(
                            "HTTP chunked trailers exceeded {MAX_HTTP_HEADER_BYTES} bytes"
                        )));
                    }
                    if rel == 0 {
                        return Ok(out);
                    }
                    cursor = next_cursor;
                    continue;
                }
                if buf.len().saturating_sub(trailer_start) >= MAX_HTTP_HEADER_BYTES {
                    return Err(AiError::Protocol(format!(
                        "HTTP chunked trailers exceeded {MAX_HTTP_HEADER_BYTES} bytes"
                    )));
                }
                let n = read_retry(stream, &mut scratch, endpoint)?;
                if n == 0 {
                    return Ok(out);
                }
                buf.extend_from_slice(&scratch[..n]);
            }
        }

        if out.len().saturating_add(chunk_len) > MAX_HTTP_BODY_BYTES {
            return Err(AiError::Protocol(format!(
                "chunked HTTP response body exceeded {MAX_HTTP_BODY_BYTES} bytes"
            )));
        }

        let needed = cursor + chunk_len + 2;
        while buf.len() < needed {
            let n = read_retry(stream, &mut scratch, endpoint)?;
            if n == 0 {
                return Err(AiError::Protocol(
                    "unexpected EOF inside HTTP chunk payload".to_string(),
                ));
            }
            buf.extend_from_slice(&scratch[..n]);
        }

        out.extend_from_slice(&buf[cursor..cursor + chunk_len]);
        if &buf[cursor + chunk_len..cursor + chunk_len + 2] != b"\r\n" {
            return Err(AiError::Protocol(
                "missing CRLF terminator after HTTP chunk payload".to_string(),
            ));
        }
        cursor += chunk_len + 2;

        // Compact already-parsed bytes periodically to keep memory bounded on long streams.
        if cursor > 65_536 {
            buf.drain(..cursor);
            cursor = 0;
        }
    }
}

fn find_crlf(slice: &[u8]) -> Option<usize> {
    slice.windows(2).position(|w| w == b"\r\n")
}

/// Extracts a JSON object from raw model text, tolerating Markdown code fences and
/// leading/trailing prose.
pub fn extract_json_object(raw: &str) -> AiResult<Value> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return Err(AiError::Protocol(
            "model returned empty response instead of JSON object".to_string(),
        ));
    }
    if trimmed.starts_with('{') {
        if let Ok(val) = serde_json::from_str::<Value>(trimmed) {
            if val.is_object() {
                return Ok(val);
            }
        }
    }

    // Strip ```json ... ``` or ``` ... ``` fences if present.
    if let Some(fence_start) = trimmed.find("```") {
        let after_fence = &trimmed[fence_start + 3..];
        let after_lang = if let Some(nl) = after_fence.find('\n') {
            &after_fence[nl + 1..]
        } else {
            after_fence
        };
        if let Some(fence_end) = after_lang.find("```") {
            let inner = after_lang[..fence_end].trim();
            if let Ok(val) = serde_json::from_str::<Value>(inner) {
                if val.is_object() {
                    return Ok(val);
                }
            }
        }
    }

    // Scan for first balanced `{ ... }` JSON object respecting string escapes.
    let bytes = trimmed.as_bytes();
    let mut idx = 0usize;
    while idx < bytes.len() {
        if bytes[idx] == b'{' {
            if let Some(end_idx) = find_matching_brace(trimmed, idx) {
                let candidate = &trimmed[idx..=end_idx];
                if let Ok(val) = serde_json::from_str::<Value>(candidate) {
                    if val.is_object() {
                        return Ok(val);
                    }
                }
            }
        }
        idx += 1;
    }

    Err(AiError::Protocol(format!(
        "could not extract a valid JSON object from model output: '{}'",
        snippet(trimmed, 180)
    )))
}

fn find_matching_brace(text: &str, open_byte_idx: usize) -> Option<usize> {
    let mut depth = 0usize;
    let mut in_string = false;
    let mut escaped = false;

    for (rel_idx, ch) in text[open_byte_idx..].char_indices() {
        if in_string {
            if escaped {
                escaped = false;
            } else if ch == '\\' {
                escaped = true;
            } else if ch == '"' {
                in_string = false;
            }
            continue;
        }

        match ch {
            '"' => in_string = true,
            '{' => depth += 1,
            '}' => {
                depth = depth.saturating_sub(1);
                if depth == 0 {
                    return Some(open_byte_idx + rel_idx);
                }
            }
            _ => {}
        }
    }
    None
}

/// Truncates UTF-8 text safely for diagnostic error messages.
#[must_use]
pub fn snippet(text: &str, max_bytes: usize) -> String {
    if text.len() <= max_bytes {
        return text.to_string();
    }
    let mut end = max_bytes;
    while end > 0 && !text.is_char_boundary(end) {
        end -= 1;
    }
    format!("{}...", &text[..end])
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_endpoints_ipv4_ipv6_prefix_and_https_rejection() {
        let ep = OllamaEndpoint::parse("http://localhost:11434").unwrap();
        assert_eq!(ep.host, "localhost");
        assert_eq!(ep.port, 11434);
        assert_eq!(ep.path_prefix, "");
        assert_eq!(ep.host_header(), "localhost:11434");

        let ep2 = OllamaEndpoint::parse("http://127.0.0.1:8080/ollama/").unwrap();
        assert_eq!(ep2.host, "127.0.0.1");
        assert_eq!(ep2.port, 8080);
        assert_eq!(ep2.path_prefix, "/ollama");
        assert_eq!(ep2.request_target("/api/tags"), "/ollama/api/tags");

        let ep3 = OllamaEndpoint::parse("http://[::1]:11434").unwrap();
        assert_eq!(ep3.host, "::1");
        assert_eq!(ep3.port, 11434);
        assert_eq!(ep3.host_header(), "[::1]:11434");

        let ep4 = OllamaEndpoint::parse("127.0.0.1").unwrap();
        assert_eq!(ep4.host, "127.0.0.1");
        assert_eq!(ep4.port, 11434);

        let ep5 = OllamaEndpoint::parse("[::1]").unwrap();
        assert_eq!(ep5.host, "::1");
        assert_eq!(ep5.port, 11434);

        let err = OllamaEndpoint::parse("https://localhost:11434").unwrap_err();
        assert!(matches!(err, AiError::InvalidEndpoint(_)));
        assert!(err.to_string().contains("HTTPS"));
    }

    #[test]
    fn extract_json_handles_fences_and_prose() {
        let direct = extract_json_object("{\"a\":1}").unwrap();
        assert_eq!(direct["a"], 1);

        let fenced = extract_json_object("Here you go:\n```json\n{\"b\": \"ok\"}\n```\n").unwrap();
        assert_eq!(fenced["b"], "ok");

        let prose = extract_json_object("Result: {\"c\": {\"nested\": \"}\"}} end").unwrap();
        assert_eq!(prose["c"]["nested"], "}");
    }

    #[test]
    fn find_header_end_picks_earliest_delimiter() {
        let lf_then_crlf =
            b"HTTP/1.0 200 OK\nContent-Type: application/json\n\n5\r\nhello\r\n0\r\n\r\n";
        assert_eq!(find_header_end(lf_then_crlf), Some((46, 2)));

        let crlf_then_lf = b"HTTP/1.1 200 OK\r\n\r\nline1\n\nline2";
        assert_eq!(find_header_end(crlf_then_lf), Some((15, 4)));

        assert_eq!(find_header_end(b"HTTP/1.1 200 OK\r\n"), None);
    }
}
