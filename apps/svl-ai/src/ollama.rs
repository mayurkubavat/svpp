//! Pure-`std` Ollama REST API client (`/api/tags`, `/api/chat`, `/api/generate`).

use serde_json::{json, Value};

use crate::error::{AiError, AiResult};
use crate::http::{http_request, snippet, HttpResponse, HttpTimeouts, OllamaEndpoint};

/// Model tag entry returned by `GET /api/tags`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InstalledModel {
    /// Model tag name (e.g. `"gemma3:12b"`, `"qwen2.5vl:7b"`).
    pub name: String,
    /// Optional model identifier.
    pub model: Option<String>,
    /// Optional model size in bytes.
    pub size: Option<u64>,
    /// Optional model family from `details.family`.
    pub family: Option<String>,
}

/// Single message in an Ollama `/api/chat` conversation.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ChatMessage {
    /// Role (`"system"`, `"user"`, `"assistant"`).
    pub role: String,
    /// Message text content.
    pub content: String,
}

impl ChatMessage {
    /// Creates a `"system"` message.
    #[must_use]
    pub fn system(content: impl Into<String>) -> Self {
        Self {
            role: "system".to_string(),
            content: content.into(),
        }
    }

    /// Creates a `"user"` message.
    #[must_use]
    pub fn user(content: impl Into<String>) -> Self {
        Self {
            role: "user".to_string(),
            content: content.into(),
        }
    }
}

/// Request parameters for `POST /api/chat`.
#[derive(Clone, Debug, PartialEq)]
pub struct ChatRequest {
    /// Target model tag (e.g. `"gemma3:12b"` or `"qwen2.5vl:7b"`).
    pub model: String,
    /// Ordered conversation messages.
    pub messages: Vec<ChatMessage>,
    /// Optional structured output format (`Some("json")`).
    pub format: Option<String>,
    /// Whether to request NDJSON streaming (`false` by default).
    pub stream: bool,
    /// Deterministic sampling temperature (`Some(0.0)` by default).
    pub temperature: Option<f64>,
}

impl ChatRequest {
    /// Creates a deterministic non-streaming JSON chat request (`temperature = 0.0`).
    #[must_use]
    pub fn json_deterministic(model: impl Into<String>, messages: Vec<ChatMessage>) -> Self {
        Self {
            model: model.into(),
            messages,
            format: Some("json".to_string()),
            stream: false,
            temperature: Some(0.0),
        }
    }
}

/// Request parameters for `POST /api/generate`.
#[derive(Clone, Debug, PartialEq)]
pub struct GenerateRequest {
    /// Target model tag.
    pub model: String,
    /// Optional system prompt.
    pub system: Option<String>,
    /// User prompt.
    pub prompt: String,
    /// Optional structured output format (`Some("json")`).
    pub format: Option<String>,
    /// Whether to request NDJSON streaming (`false` by default).
    pub stream: bool,
    /// Deterministic sampling temperature (`Some(0.0)` by default).
    pub temperature: Option<f64>,
}

/// Normalized response from Ollama `/api/chat` or `/api/generate`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InferenceResponse {
    /// Model tag that generated the response.
    pub model: String,
    /// Aggregated assistant text content.
    pub content: String,
    /// Total duration reported by Ollama in nanoseconds, if available.
    pub total_duration_ns: Option<u64>,
    /// Prompt evaluation token count reported by Ollama, if available.
    pub prompt_eval_count: Option<u64>,
    /// Generated token count reported by Ollama, if available.
    pub eval_count: Option<u64>,
}

/// Synchronous pure-`std` HTTP/1.1 client for a local or remote Ollama server.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct OllamaClient {
    endpoint: OllamaEndpoint,
    timeouts: HttpTimeouts,
}

impl OllamaClient {
    /// Creates an [`OllamaClient`] from a parsed [`OllamaEndpoint`] and timeouts.
    #[must_use]
    pub const fn new(endpoint: OllamaEndpoint, timeouts: HttpTimeouts) -> Self {
        Self { endpoint, timeouts }
    }

    /// Parses `url` and builds an [`OllamaClient`] with `timeouts`.
    pub fn from_url(url: &str, timeouts: HttpTimeouts) -> AiResult<Self> {
        let endpoint = OllamaEndpoint::parse(url)?;
        Ok(Self::new(endpoint, timeouts))
    }

    /// Returns the configured [`OllamaEndpoint`].
    #[must_use]
    pub const fn endpoint(&self) -> &OllamaEndpoint {
        &self.endpoint
    }

    /// Returns the active [`HttpTimeouts`].
    #[must_use]
    pub const fn timeouts(&self) -> HttpTimeouts {
        self.timeouts
    }

    /// Queries `GET /api/tags` and returns all installed models.
    pub fn list_tags(&self) -> AiResult<Vec<InstalledModel>> {
        let resp = http_request(&self.endpoint, "GET", "/api/tags", None, self.timeouts)?;
        ensure_success(&self.endpoint, "/api/tags", &resp)?;
        let val: Value = serde_json::from_slice(&resp.body)
            .map_err(|err| AiError::Protocol(format!("invalid JSON from /api/tags: {err}")))?;
        let Some(models_arr) = val.get("models").and_then(Value::as_array) else {
            return Err(AiError::Protocol(
                "missing `models` array in /api/tags response".to_string(),
            ));
        };
        let mut out = Vec::with_capacity(models_arr.len());
        for entry in models_arr {
            let Some(name) = entry.get("name").and_then(Value::as_str) else {
                continue;
            };
            let model = entry
                .get("model")
                .and_then(Value::as_str)
                .map(ToString::to_string);
            let size = entry.get("size").and_then(Value::as_u64);
            let family = entry
                .get("details")
                .and_then(|d| d.get("family"))
                .and_then(Value::as_str)
                .map(ToString::to_string);
            out.push(InstalledModel {
                name: name.to_string(),
                model,
                size,
                family,
            });
        }
        Ok(out)
    }

    /// Invokes `POST /api/chat` (supporting both single JSON and NDJSON streaming responses).
    pub fn chat(&self, req: &ChatRequest) -> AiResult<InferenceResponse> {
        let messages_json: Vec<Value> = req
            .messages
            .iter()
            .map(|m| {
                json!({
                    "role": m.role,
                    "content": m.content,
                })
            })
            .collect();
        let mut payload = json!({
            "model": req.model,
            "messages": messages_json,
            "stream": req.stream,
        });
        if let Some(obj) = payload.as_object_mut() {
            if let Some(fmt) = &req.format {
                obj.insert("format".to_string(), Value::String(fmt.clone()));
            }
            if let Some(temp) = req.temperature {
                obj.insert("options".to_string(), json!({ "temperature": temp }));
            }
        }
        let body = serde_json::to_vec(&payload).map_err(|err| {
            AiError::Protocol(format!("failed serializing /api/chat request: {err}"))
        })?;
        let resp = http_request(
            &self.endpoint,
            "POST",
            "/api/chat",
            Some(&body),
            self.timeouts,
        )?;
        ensure_success(&self.endpoint, "/api/chat", &resp)?;
        parse_inference_response(&resp, &req.model, true)
    }

    /// Invokes `POST /api/generate` (supporting both single JSON and NDJSON streaming responses).
    pub fn generate(&self, req: &GenerateRequest) -> AiResult<InferenceResponse> {
        let mut payload = json!({
            "model": req.model,
            "prompt": req.prompt,
            "stream": req.stream,
        });
        if let Some(obj) = payload.as_object_mut() {
            if let Some(sys) = &req.system {
                obj.insert("system".to_string(), Value::String(sys.clone()));
            }
            if let Some(fmt) = &req.format {
                obj.insert("format".to_string(), Value::String(fmt.clone()));
            }
            if let Some(temp) = req.temperature {
                obj.insert("options".to_string(), json!({ "temperature": temp }));
            }
        }
        let body = serde_json::to_vec(&payload).map_err(|err| {
            AiError::Protocol(format!("failed serializing /api/generate request: {err}"))
        })?;
        let resp = http_request(
            &self.endpoint,
            "POST",
            "/api/generate",
            Some(&body),
            self.timeouts,
        )?;
        ensure_success(&self.endpoint, "/api/generate", &resp)?;
        parse_inference_response(&resp, &req.model, false)
    }
}

fn ensure_success(endpoint: &OllamaEndpoint, api_path: &str, resp: &HttpResponse) -> AiResult<()> {
    if (200..300).contains(&resp.status) {
        return Ok(());
    }
    let body_text = String::from_utf8_lossy(&resp.body);
    let message = serde_json::from_str::<Value>(&body_text)
        .ok()
        .and_then(|v| {
            v.get("error")
                .and_then(Value::as_str)
                .map(ToString::to_string)
        })
        .unwrap_or_else(|| {
            let trimmed = body_text.trim();
            if trimmed.is_empty() {
                format!("HTTP status {}", resp.status)
            } else {
                snippet(trimmed, 256)
            }
        });
    Err(AiError::HttpStatus {
        status: resp.status,
        endpoint: format!("{}{}", endpoint.base_url(), api_path),
        message,
    })
}

fn parse_inference_response(
    resp: &HttpResponse,
    requested_model: &str,
    is_chat: bool,
) -> AiResult<InferenceResponse> {
    let text = std::str::from_utf8(&resp.body)
        .map_err(|_| AiError::Protocol("Ollama response body is not valid UTF-8".to_string()))?;
    let trimmed = text.trim();
    if trimmed.is_empty() {
        return Err(AiError::Protocol(
            "Ollama returned an empty response body".to_string(),
        ));
    }

    let is_explicit_ndjson = resp
        .content_type
        .as_deref()
        .is_some_and(|ct| ct.to_ascii_lowercase().contains("ndjson"));

    if !is_explicit_ndjson {
        match serde_json::from_str::<Value>(trimmed) {
            Ok(val) => return value_to_inference(&val, requested_model, is_chat),
            Err(single_err) if !trimmed.contains('\n') => {
                return Err(AiError::Protocol(format!(
                    "invalid JSON from Ollama: {single_err} ('{}')",
                    snippet(trimmed, 120)
                )));
            }
            Err(_) => {}
        }
    }

    // Aggregate NDJSON lines (`stream: true` or multi-line JSON).
    let mut combined = String::new();
    let mut model = requested_model.to_string();
    let mut total_duration_ns = None;
    let mut prompt_eval_count = None;
    let mut eval_count = None;
    let mut parsed_lines = 0usize;

    for raw_line in trimmed.lines() {
        let line = raw_line.trim();
        if line.is_empty() {
            continue;
        }
        let val: Value = serde_json::from_str(line).map_err(|err| {
            AiError::Protocol(format!(
                "invalid NDJSON line from Ollama: {err} ('{}')",
                snippet(line, 120)
            ))
        })?;
        if let Some(err_msg) = val.get("error").and_then(Value::as_str) {
            return Err(AiError::Protocol(format!("Ollama stream error: {err_msg}")));
        }
        parsed_lines += 1;
        if let Some(m) = val.get("model").and_then(Value::as_str) {
            model = m.to_string();
        }
        let delta = extract_content_field(&val, is_chat);
        if let Some(piece) = delta {
            combined.push_str(piece);
        }
        if let Some(d) = val.get("total_duration").and_then(Value::as_u64) {
            total_duration_ns = Some(d);
        }
        if let Some(p) = val.get("prompt_eval_count").and_then(Value::as_u64) {
            prompt_eval_count = Some(p);
        }
        if let Some(e) = val.get("eval_count").and_then(Value::as_u64) {
            eval_count = Some(e);
        }
    }

    if parsed_lines == 0 {
        return Err(AiError::Protocol(
            "Ollama returned no JSON objects".to_string(),
        ));
    }

    Ok(InferenceResponse {
        model,
        content: combined,
        total_duration_ns,
        prompt_eval_count,
        eval_count,
    })
}

fn value_to_inference(
    val: &Value,
    requested_model: &str,
    is_chat: bool,
) -> AiResult<InferenceResponse> {
    if let Some(err_msg) = val.get("error").and_then(Value::as_str) {
        return Err(AiError::Protocol(format!("Ollama error: {err_msg}")));
    }
    let model = val
        .get("model")
        .and_then(Value::as_str)
        .unwrap_or(requested_model)
        .to_string();
    let content = extract_content_field(val, is_chat)
        .ok_or_else(|| {
            AiError::Protocol(if is_chat {
                "missing `message.content` in /api/chat response".to_string()
            } else {
                "missing `response` in /api/generate response".to_string()
            })
        })?
        .to_string();
    Ok(InferenceResponse {
        model,
        content,
        total_duration_ns: val.get("total_duration").and_then(Value::as_u64),
        prompt_eval_count: val.get("prompt_eval_count").and_then(Value::as_u64),
        eval_count: val.get("eval_count").and_then(Value::as_u64),
    })
}

fn extract_content_field(val: &Value, is_chat: bool) -> Option<&str> {
    if is_chat {
        val.get("message")
            .and_then(|m| m.get("content"))
            .and_then(Value::as_str)
            .or_else(|| val.get("response").and_then(Value::as_str))
    } else {
        val.get("response").and_then(Value::as_str).or_else(|| {
            val.get("message")
                .and_then(|m| m.get("content"))
                .and_then(Value::as_str)
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_pretty_printed_single_json_and_ndjson_fallback() {
        let pretty = serde_json::to_string_pretty(&json!({
            "model": "qwen2.5vl:7b",
            "message": {
                "role": "assistant",
                "content": "{\"root_cause\":\"ok\"}"
            },
            "done": true,
            "eval_count": 7
        }))
        .unwrap();
        let resp = HttpResponse {
            status: 200,
            content_type: Some("application/json".to_string()),
            body: pretty.into_bytes(),
        };
        let parsed = parse_inference_response(&resp, "qwen2.5vl:7b", true).unwrap();
        assert_eq!(parsed.model, "qwen2.5vl:7b");
        assert_eq!(parsed.content, "{\"root_cause\":\"ok\"}");
        assert_eq!(parsed.eval_count, Some(7));

        // Multi-object NDJSON still succeeds even without `application/x-ndjson`.
        let ndjson_body = concat!(
            "{\"model\":\"gemma3:12b\",\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"a\\\":\"},\"done\":false}\n",
            "{\"model\":\"gemma3:12b\",\"message\":{\"role\":\"assistant\",\"content\":\"1}\"},\"done\":true}\n",
        );
        let ndjson_resp = HttpResponse {
            status: 200,
            content_type: Some("application/json".to_string()),
            body: ndjson_body.as_bytes().to_vec(),
        };
        let parsed_ndjson = parse_inference_response(&ndjson_resp, "gemma3:12b", true).unwrap();
        assert_eq!(parsed_ndjson.content, "{\"a\":1}");
    }
}
