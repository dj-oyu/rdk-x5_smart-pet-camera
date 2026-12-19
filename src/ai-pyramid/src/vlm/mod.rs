use std::time::Duration;

mod client;
mod observations;
mod parser;

pub use client::VlmClient;
pub use observations::Observation;
pub use parser::{VlmResponse, parse_vlm_response};

#[cfg(test)]
use parser::strip_think;

#[derive(Debug, Clone)]
pub struct VlmConfig {
    pub base_url: String,
    pub model: String,
    pub max_tokens: u32,
    /// Per-photo captioning timeout. One 384x384 frame takes ~5-6s on the
    /// AX650 with Qwen3.5-2B, so 30s is generous for that path.
    pub timeout: Duration,
    /// Daily summary timeout. The summary sends up to `DAY_SUMMARY_OBS_LIMIT`
    /// observations (plus a photo) in one request, which measured ~11s on an
    /// idle NPU but exceeds the captioning timeout when the device is busy —
    /// and a timeout there is surfaced to the UI as the summary text.
    pub summary_timeout: Duration,
}

impl Default for VlmConfig {
    fn default() -> Self {
        Self {
            base_url: "http://localhost:8000".into(),
            model: "AXERA-TECH/Qwen3-VL-2B-Instruct-GPTQ-Int4-C256-P3584-CTX4095".into(),
            max_tokens: 128,
            timeout: Duration::from_secs(30),
            summary_timeout: Duration::from_secs(120),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn jpeg_fixture() -> tempfile::NamedTempFile {
        let tmp = tempfile::Builder::new().suffix(".jpg").tempfile().unwrap();
        image::RgbImage::new(1, 1).save(tmp.path()).unwrap();
        tmp
    }

    #[test]
    fn parse_valid_json() {
        let raw = r#"{"is_valid": true, "caption": "A tabby cat resting on a wall", "behavior": "resting"}"#;
        let resp = parse_vlm_response(raw).unwrap();
        assert!(resp.is_valid);
        assert_eq!(resp.caption, "A tabby cat resting on a wall");
        assert_eq!(resp.behavior, "resting");
    }

    #[test]
    fn parse_with_markdown_fences() {
        let raw = "```json\n{\"is_valid\": false, \"caption\": \"\", \"behavior\": \"other\"}\n```";
        let resp = parse_vlm_response(raw).unwrap();
        assert!(!resp.is_valid);
    }

    #[test]
    fn parse_missing_optional_fields() {
        let raw = r#"{"is_valid": true}"#;
        let resp = parse_vlm_response(raw).unwrap();
        assert!(resp.is_valid);
        assert_eq!(resp.caption, "");
        assert_eq!(resp.behavior, "");
    }

    #[test]
    fn parse_invalid_json() {
        let raw = "not json at all";
        assert!(parse_vlm_response(raw).is_err());
    }

    #[test]
    fn minicpm_presence_keeps_uncertainty_separate_from_no_cat() {
        use super::parser::parse_cat_presence;

        assert_eq!(parse_cat_presence("Yes, a cat is visible."), Some(true));
        assert_eq!(
            parse_cat_presence("After checking the four panels:\nNO"),
            Some(false)
        );
        assert_eq!(parse_cat_presence("No idea."), None);
        assert_eq!(parse_cat_presence(r#"{"cat":"unknown"}"#), None);
    }

    #[test]
    fn minicpm_accepts_a_plain_caption_with_an_optional_behavior() {
        let result =
            client::parse_minicpm_caption("A cat sits near a bowl.\nBehavior: resting", true)
                .unwrap();
        assert!(result.is_valid);
        assert_eq!(result.caption, "A cat sits near a bowl.");
        assert_eq!(result.behavior, "resting");
        let result = client::parse_minicpm_caption("The room is empty.", false).unwrap();
        assert!(!result.is_valid);
        assert_eq!(result.behavior, "other");
    }

    #[test]
    fn parse_with_think_wrapper() {
        let raw = "<think>\n\n</think>\n\n{\"is_valid\": true, \"caption\": \"cat eating\", \"behavior\": \"eating\"}";
        let resp = parse_vlm_response(raw).unwrap();
        assert!(resp.is_valid);
        assert_eq!(resp.behavior, "eating");
    }

    #[test]
    fn parse_with_think_and_fences() {
        let raw = "<think>\nThinking...\n</think>\n\n```json\n{\"is_valid\": false, \"caption\": \"no cat\", \"behavior\": \"other\"}\n```";
        let resp = parse_vlm_response(raw).unwrap();
        assert!(!resp.is_valid);
        assert_eq!(resp.behavior, "other");
    }

    #[test]
    fn parse_with_whitespace() {
        let raw =
            "  \n  {\"is_valid\": true, \"caption\": \"cat\", \"behavior\": \"eating\"}  \n  ";
        let resp = parse_vlm_response(raw).unwrap();
        assert!(resp.is_valid);
    }

    #[test]
    fn strip_think_removes_well_formed_block() {
        let raw = "<think>internal reasoning</think>\n猫はテーブルで食事をしていました。";
        assert_eq!(strip_think(raw), "猫はテーブルで食事をしていました。");
    }

    #[test]
    fn strip_think_handles_unterminated_block() {
        // If the assistant produces an opening <think> but the response gets
        // truncated before the closer, drop everything after the opener so we
        // never surface raw reasoning to the user.
        let raw = "前置き<think>unterminated reasoning that never closes";
        assert_eq!(strip_think(raw), "前置き");
    }

    #[test]
    fn strip_think_passes_through_clean_text() {
        let raw = "猫は窓辺で日向ぼっこをしていました。";
        assert_eq!(strip_think(raw), "猫は窓辺で日向ぼっこをしていました。");
    }

    #[test]
    fn strip_think_handles_multiple_blocks() {
        let raw = "<think>a</think>あ<think>b</think>い";
        assert_eq!(strip_think(raw), "あい");
    }

    #[tokio::test]
    async fn client_with_mock_server() {
        use axum::{Json, Router, routing::post};

        let tmp = jpeg_fixture();

        // Mock VLM API using axum
        let app = Router::new().route("/v1/chat/completions", post(|| async {
            Json(serde_json::json!({
                "choices": [{
                    "message": {
                        "content": r#"{"is_valid": true, "caption": "A ginger cat", "behavior": "resting"}"#
                    }
                }]
            }))
        }));

        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        tokio::spawn(async move {
            axum::serve(listener, app).await.ok();
        });

        let client = VlmClient::new(VlmConfig {
            base_url: format!("http://{addr}"),
            ..Default::default()
        });

        let resp = client.analyze(tmp.path()).await.unwrap();
        assert!(resp.is_valid);
        assert_eq!(resp.caption, "A ginger cat");
        assert_eq!(resp.behavior, "resting");
    }

    #[tokio::test]
    async fn analyze_retries_once_after_http_error() {
        use axum::{Json, Router, http::StatusCode, response::IntoResponse, routing::post};
        use std::sync::{
            Arc,
            atomic::{AtomicUsize, Ordering},
        };

        let attempts = Arc::new(AtomicUsize::new(0));
        let seen = attempts.clone();
        let app = Router::new().route(
            "/v1/chat/completions",
            post(move || {
                let seen = seen.clone();
                async move {
                    if seen.fetch_add(1, Ordering::SeqCst) == 0 {
                        return (StatusCode::SERVICE_UNAVAILABLE, "warming up").into_response();
                    }
                    Json(serde_json::json!({
                        "choices": [{
                            "message": {
                                "content": r#"{"is_valid": true, "caption": "Recovered", "behavior": "resting"}"#
                            }
                        }]
                    }))
                    .into_response()
                }
            }),
        );
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        tokio::spawn(async move {
            axum::serve(listener, app).await.ok();
        });
        let client = VlmClient::new(VlmConfig {
            base_url: format!("http://{addr}"),
            ..Default::default()
        });

        let tmp = jpeg_fixture();
        let response = client.analyze(tmp.path()).await.unwrap();

        assert_eq!(response.caption, "Recovered");
        assert_eq!(attempts.load(Ordering::SeqCst), 2);
    }

    #[tokio::test]
    async fn minicpm_caption_cannot_override_the_separate_presence_decision() {
        use axum::{Json, Router, routing::post};
        use serde_json::{Value, json};

        let tmp = jpeg_fixture();
        let expected_image = std::fs::read(tmp.path()).unwrap();
        let app = Router::new().route("/v1/chat/completions", post(move |Json(body): Json<Value>| {
            let expected_image = expected_image.clone();
            async move {
                use base64::Engine;
                let content = body["messages"][0]["content"].as_array().unwrap();
                let image = content[1]["image_url"]["url"].as_str().unwrap();
                let jpeg = image.strip_prefix("data:image/jpeg;base64,").unwrap();
                assert_eq!(base64::engine::general_purpose::STANDARD.decode(jpeg).unwrap(), expected_image);
                let answer = if content[0]["text"].as_str().unwrap().contains("YES or NO") {
                    "Yes, a cat is visible."
                } else {
                    r#"{"cat": false, "caption": "A cat rests on a chair.", "behavior": "resting"}"#
                };
                Json(json!({"choices": [{"message": {"content": answer}}]}))
            }
        }));
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        tokio::spawn(async move {
            axum::serve(listener, app).await.unwrap();
        });
        let client = VlmClient::new(VlmConfig {
            base_url: format!("http://{addr}"),
            model: "AXERA-TECH/MiniCPM-V-4.6-GPTQ-AX650-INT4-C256-P6K-CTX8K".into(),
            ..Default::default()
        });

        let response = client.analyze(tmp.path()).await.unwrap();
        assert!(response.is_valid);
        assert_eq!(response.behavior, "resting");
    }

    #[tokio::test]
    async fn summary_outlives_the_captioning_timeout() {
        use axum::{Json, Router, routing::post};

        // A server slower than the captioning budget but well inside the
        // summary budget: captioning must give up, the summary must not.
        async fn slow_summary() -> Json<serde_json::Value> {
            tokio::time::sleep(Duration::from_millis(300)).await;
            Json(serde_json::json!({
                "choices": [{"message": {"content": "猫は窓辺にいました。日中は静かでした。"}}]
            }))
        }

        let app = Router::new().route("/v1/chat/completions", post(slow_summary));
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        tokio::spawn(async move {
            axum::serve(listener, app).await.ok();
        });

        let client = VlmClient::new(VlmConfig {
            base_url: format!("http://{addr}"),
            timeout: Duration::from_millis(100),
            summary_timeout: Duration::from_secs(10),
            ..Default::default()
        });

        let day = vec![Observation {
            captured_at: crate::timestamps::from_camera_local(
                chrono::NaiveDate::from_ymd_opt(2026, 8, 23)
                    .unwrap()
                    .and_hms_opt(12, 0, 0)
                    .unwrap(),
            ),
            caption: "a cat by the window".to_string(),
        }];
        let summary = client.summarize_day(&day, None).await.unwrap();
        assert_eq!(summary, "猫は窓辺にいました。日中は静かでした。");

        // Same client, captioning path: still bound by the short timeout.
        let tmp = jpeg_fixture();
        assert!(client.analyze(tmp.path()).await.is_err());
    }
}
