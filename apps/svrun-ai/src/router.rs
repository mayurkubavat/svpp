//! Task-based Ollama model routing and `/api/tags` discovery fallback.

use crate::error::{AiError, AiResult};
use crate::ollama::{InstalledModel, OllamaClient};

/// Default fast model for NL-to-`WaveDb`, UI focus, and cluster briefs.
pub const DEFAULT_FAST_MODEL: &str = "gemma3:12b";
/// Default coder model for cited root-cause diagnosis and SC-vs-RTL divergence triage.
pub const DEFAULT_CODER_MODEL: &str = "qwen2.5-coder:7b";

/// Logical model specialization role.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ModelRole {
    /// Fast natural-language planning, UI focus, and concise briefs (Gemma 3 family).
    Fast,
    /// Hardware/RTL/SystemC root-cause diagnosis and divergence triage (Qwen Coder / Qwen / Gemma 3).
    Coder,
}

impl ModelRole {
    /// Lowercase wire name for JSON telemetry.
    #[must_use]
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Fast => "fast",
            Self::Coder => "coder",
        }
    }

    /// Default primary tag requested for this role when no explicit override is set.
    #[must_use]
    pub const fn default_model(self) -> &'static str {
        match self {
            Self::Fast => DEFAULT_FAST_MODEL,
            Self::Coder => DEFAULT_CODER_MODEL,
        }
    }
}

/// Recorded model resolution result including fallback status and installed tags.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ModelSelection {
    /// Role requested by the workflow.
    pub role: ModelRole,
    /// Requested model tag (override or role default).
    pub requested: String,
    /// Actual installed model tag selected from `/api/tags`.
    pub resolved: String,
    /// True when `resolved` differs from `requested` via fallback routing.
    pub fallback_used: bool,
    /// All model tags discovered from Ollama `/api/tags`.
    pub available_models: Vec<String>,
}

/// Routes [`ModelRole::Fast`] and [`ModelRole::Coder`] requests against Ollama `/api/tags`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ModelRouter {
    /// Optional explicit override for [`ModelRole::Fast`].
    pub fast_override: Option<String>,
    /// Optional explicit override for [`ModelRole::Coder`].
    pub coder_override: Option<String>,
    /// Allow fallback when an explicit override is missing from `/api/tags`.
    pub allow_fallback: bool,
}

impl ModelRouter {
    /// Creates a [`ModelRouter`] with optional overrides and fallback behavior.
    #[must_use]
    pub fn new(
        fast_override: Option<String>,
        coder_override: Option<String>,
        allow_fallback: bool,
    ) -> Self {
        Self {
            fast_override: normalize_opt(fast_override),
            coder_override: normalize_opt(coder_override),
            allow_fallback,
        }
    }

    /// Discovers installed tags from `client` and selects the best matching model for `role`.
    pub fn resolve(&self, client: &OllamaClient, role: ModelRole) -> AiResult<ModelSelection> {
        let tags = client.list_tags()?;
        self.resolve_from_tags(role, &tags)
    }

    /// Resolves `role` against a pre-fetched list of installed models.
    pub fn resolve_from_tags(
        &self,
        role: ModelRole,
        installed: &[InstalledModel],
    ) -> AiResult<ModelSelection> {
        let available_models: Vec<String> = installed.iter().map(|m| m.name.clone()).collect();
        let explicit = match role {
            ModelRole::Fast => self.fast_override.as_deref(),
            ModelRole::Coder => self.coder_override.as_deref(),
        };

        if let Some(requested) = explicit {
            if let Some(exact) = find_exact_tag(requested, &available_models) {
                return Ok(ModelSelection {
                    role,
                    requested: requested.to_string(),
                    resolved: exact,
                    fallback_used: false,
                    available_models,
                });
            }
            if !self.allow_fallback {
                return Err(AiError::ModelNotFound {
                    requested: requested.to_string(),
                    available: available_models,
                });
            }
            let fallback = select_role_fallback(role, &available_models).ok_or_else(|| {
                AiError::ModelNotFound {
                    requested: requested.to_string(),
                    available: available_models.clone(),
                }
            })?;
            return Ok(ModelSelection {
                role,
                requested: requested.to_string(),
                resolved: fallback,
                fallback_used: true,
                available_models,
            });
        }

        let requested = role.default_model();
        if let Some(exact) = find_exact_tag(requested, &available_models) {
            return Ok(ModelSelection {
                role,
                requested: requested.to_string(),
                resolved: exact,
                fallback_used: false,
                available_models,
            });
        }

        let resolved = select_role_fallback(role, &available_models).ok_or_else(|| {
            AiError::ModelNotFound {
                requested: requested.to_string(),
                available: available_models.clone(),
            }
        })?;

        Ok(ModelSelection {
            role,
            requested: requested.to_string(),
            resolved,
            fallback_used: true,
            available_models,
        })
    }
}

fn normalize_opt(opt: Option<String>) -> Option<String> {
    opt.and_then(|s| {
        let trimmed = s.trim();
        if trimmed.is_empty() {
            None
        } else {
            Some(trimmed.to_string())
        }
    })
}

fn find_exact_tag(requested: &str, available: &[String]) -> Option<String> {
    let req_lower = requested.to_ascii_lowercase();
    if let Some(found) = available
        .iter()
        .find(|tag| tag.to_ascii_lowercase() == req_lower)
    {
        return Some(found.clone());
    }
    if !req_lower.contains(':') {
        let with_latest = format!("{req_lower}:latest");
        if let Some(found) = available
            .iter()
            .find(|tag| tag.to_ascii_lowercase() == with_latest)
        {
            return Some(found.clone());
        }
    }
    None
}

fn select_role_fallback(role: ModelRole, available: &[String]) -> Option<String> {
    match role {
        ModelRole::Fast => {
            for candidate in ["gemma3:12b", "gemma3:4b", "gemma3:27b"] {
                if let Some(hit) = find_exact_tag(candidate, available) {
                    return Some(hit);
                }
            }
            if let Some(hit) = find_prefix_tag("gemma3", available) {
                return Some(hit);
            }
            if let Some(hit) = find_prefix_tag("gemma", available) {
                return Some(hit);
            }
            available.first().cloned()
        }
        ModelRole::Coder => {
            for candidate in ["qwen2.5-coder:7b", "qwen2.5-coder:14b", "qwen2.5-coder:32b"] {
                if let Some(hit) = find_exact_tag(candidate, available) {
                    return Some(hit);
                }
            }
            if let Some(hit) = available.iter().find(|tag| {
                let low = tag.to_ascii_lowercase();
                low.starts_with("qwen") && low.contains("coder")
            }) {
                return Some(hit.clone());
            }
            if let Some(hit) = find_prefix_tag("qwen", available) {
                return Some(hit);
            }
            for candidate in ["gemma3:12b", "gemma3:4b"] {
                if let Some(hit) = find_exact_tag(candidate, available) {
                    return Some(hit);
                }
            }
            if let Some(hit) = find_prefix_tag("gemma", available) {
                return Some(hit);
            }
            available.first().cloned()
        }
    }
}

fn find_prefix_tag(prefix: &str, available: &[String]) -> Option<String> {
    available
        .iter()
        .find(|tag| tag.to_ascii_lowercase().starts_with(prefix))
        .cloned()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tag(name: &str) -> InstalledModel {
        InstalledModel {
            name: name.to_string(),
            model: None,
            size: None,
            family: None,
        }
    }

    #[test]
    fn resolves_local_tags_with_qwen_vl_fallback_and_strict_override() {
        let installed = vec![tag("qwen2.5vl:7b"), tag("gemma3:4b"), tag("gemma3:12b")];
        let router = ModelRouter::default();

        let fast = router
            .resolve_from_tags(ModelRole::Fast, &installed)
            .unwrap();
        assert_eq!(fast.resolved, "gemma3:12b");
        assert!(!fast.fallback_used);

        let coder = router
            .resolve_from_tags(ModelRole::Coder, &installed)
            .unwrap();
        assert_eq!(coder.requested, "qwen2.5-coder:7b");
        assert_eq!(coder.resolved, "qwen2.5vl:7b");
        assert!(coder.fallback_used);

        let strict = ModelRouter::new(None, Some("qwen2.5-coder:7b".to_string()), false);
        let err = strict
            .resolve_from_tags(ModelRole::Coder, &installed)
            .unwrap_err();
        assert!(matches!(err, AiError::ModelNotFound { .. }));

        let allowed = ModelRouter::new(None, Some("qwen2.5-coder:7b".to_string()), true);
        let ok = allowed
            .resolve_from_tags(ModelRole::Coder, &installed)
            .unwrap();
        assert_eq!(ok.resolved, "qwen2.5vl:7b");
        assert!(ok.fallback_used);
    }
}
