//! Explicit, bounded evaluation of human-labelled detections with Decisions.
use super::{AppState, sanitize_filename};
use axum::{
    Json,
    extract::State,
    http::{HeaderMap, StatusCode, Uri},
};
use base64::{Engine, engine::general_purpose::STANDARD};
use serde::{Deserialize, Serialize};
use std::collections::HashSet;
use std::io::Cursor;
use std::time::Duration;

const MAX_IMAGES: usize = 10;
#[derive(Deserialize)]
pub(super) struct Request {
    samples: Vec<Sample>,
}
#[derive(Deserialize)]
struct Sample {
    photo_id: i64,
    detection_id: i64,
}
#[derive(Serialize)]
pub(super) struct ResultItem {
    detection_id: i64,
    choice: Option<String>,
    confidence: Option<f64>,
    error: Option<String>,
}

pub(super) async fn decisions(
    State(state): State<AppState>,
    headers: HeaderMap,
    uri: Uri,
    Json(request): Json<Request>,
) -> Result<Json<Vec<ResultItem>>, (StatusCode, String)> {
    // Avoid cross-origin pages initiating billable calls using a browser's session.
    let host = headers
        .get("host")
        .and_then(|h| h.to_str().ok())
        .or_else(|| uri.authority().map(|a| a.as_str()))
        .unwrap_or("");
    let origin = headers
        .get("origin")
        .and_then(|h| h.to_str().ok())
        .unwrap_or("");
    let origin_host = origin
        .strip_prefix("https://")
        .or_else(|| origin.strip_prefix("http://"));
    if host.is_empty() || origin_host != Some(host) {
        return Err((StatusCode::FORBIDDEN, "same-origin request required".into()));
    }
    let mut seen = HashSet::new();
    if request.samples.is_empty()
        || request.samples.len() > MAX_IMAGES
        || request.samples.iter().any(|s| !seen.insert(s.detection_id))
    {
        return Err((
            StatusCode::BAD_REQUEST,
            "choose 1–10 distinct images".into(),
        ));
    }
    let key = headers
        .get(axum::http::header::AUTHORIZATION)
        .and_then(|value| value.to_str().ok())
        .and_then(|value| value.strip_prefix("Bearer "))
        .filter(|value| {
            !value.is_empty() && value.len() <= 512 && !value.chars().any(char::is_whitespace)
        })
        .ok_or((
            StatusCode::BAD_REQUEST,
            "API key is required for each evaluation".into(),
        ))?;
    let _guard = state.identity_eval_lock.try_lock().map_err(|_| {
        (
            StatusCode::CONFLICT,
            "an evaluation is already running".into(),
        )
    })?;
    let client = reqwest::Client::builder()
        .timeout(Duration::from_secs(45))
        .build()
        .map_err(|_| {
            (
                StatusCode::INTERNAL_SERVER_ERROR,
                "HTTP client unavailable".into(),
            )
        })?;
    let mut results = Vec::new();
    let mut stopped = false;
    for sample in request.samples {
        if stopped {
            results.push(ResultItem {
                detection_id: sample.detection_id,
                choice: None,
                confidence: None,
                error: Some("skipped after previous error".into()),
            });
            continue;
        }
        let result = evaluate_one(&state, &client, key, &sample).await;
        results.push(match result {
            Ok((choice, confidence)) => ResultItem {
                detection_id: sample.detection_id,
                choice: Some(choice),
                confidence,
                error: None,
            },
            Err(error) => {
                stopped = true;
                ResultItem {
                    detection_id: sample.detection_id,
                    choice: None,
                    confidence: None,
                    error: Some(error),
                }
            }
        });
    }
    Ok(Json(results))
}

async fn evaluate_one(
    state: &AppState,
    client: &reqwest::Client,
    key: &str,
    sample: &Sample,
) -> Result<(String, Option<f64>), String> {
    let photo = state
        .queries()
        .get_event_by_id(sample.photo_id)
        .await?
        .ok_or("photo not found")?;
    let det = state
        .queries()
        .get_detections(sample.photo_id)
        .await?
        .into_iter()
        .find(|d| {
            d.id == sample.detection_id
                && d.yolo_class.as_deref() == Some("cat")
                && is_evaluation_label(d.pet_id_override.as_deref())
        })
        .ok_or("human-labelled cat detection not found")?;
    let bytes = tokio::fs::read(
        state
            .photos_dir
            .join(sanitize_filename(&photo.source_filename)),
    )
    .await
    .map_err(|_| "photo not found")?;
    let jpeg = crop_jpeg(&bytes, det.bbox_x, det.bbox_y, det.bbox_w, det.bbox_h)?;
    let payload = serde_json::json!({
        "model": "gpt-6-luna",
        "input": [{"role":"user", "content":[{"type":"input_text", "text":"Inspect this camera image. It may contain no cat. Night images may be infrared and nearly monochrome."}, {"type":"input_image", "image_url":format!("data:image/jpeg;base64,{}", STANDARD.encode(jpeg))}]}],
        "questions": [{"type":"choice", "name":"cat_identity", "instructions":"Determine which cats are visible in the image. Choose both only if both the calico and orange tabby are visible. Choose no_cat if no cat is visible, and unknown when presence or identity is uncertain. Do not guess from the background.", "choices":[
            {"value":"mike", "description":"The calico cat, with prominent white areas and irregular dark or orange patches."},
            {"value":"chatora", "description":"The orange tabby, generally darker and more uniformly toned in infrared, with tabby stripes."},
            {"value":"both", "description":"Both the calico and the orange tabby are visible in the same image."},
            {"value":"no_cat", "description":"There is no cat visible in this image."},
            {"value":"unknown", "description":"It is uncertain whether a cat is visible, or a visible cat cannot be identified."}
        ]}]
    });
    let response = client
        .post("https://api.openai.com/v1/decisions")
        .bearer_auth(key)
        .json(&payload)
        .send()
        .await
        .map_err(|_| "Decisions request failed or timed out")?;
    if !response.status().is_success() {
        return Err(format!(
            "Decisions API returned HTTP {}",
            response.status().as_u16()
        ));
    }
    let json: serde_json::Value = response
        .json()
        .await
        .map_err(|_| "invalid Decisions response")?;
    let answer = json
        .get("answers")
        .and_then(|a| a.as_array())
        .and_then(|a| a.first())
        .ok_or("missing Decisions answer")?;
    let choice = answer
        .get("choice")
        .and_then(|v| v.as_str())
        .filter(|s| matches!(*s, "mike" | "chatora" | "both" | "no_cat" | "unknown"))
        .ok_or("Decisions refused or returned an invalid answer")?;
    Ok((
        choice.to_owned(),
        answer.get("confidence").and_then(|v| v.as_f64()),
    ))
}

fn is_evaluation_label(label: Option<&str>) -> bool {
    matches!(label, Some("mike" | "chatora" | "both" | "false_positive"))
}

fn crop_jpeg(bytes: &[u8], x: i32, y: i32, w: i32, h: i32) -> Result<Vec<u8>, String> {
    let img = image::load_from_memory_with_format(bytes, image::ImageFormat::Jpeg)
        .map_err(|_| "invalid comic image")?
        .to_rgb8();
    if x < 0
        || y < 0
        || w <= 0
        || h <= 0
        || (x as u32)
            .checked_add(w as u32)
            .is_none_or(|v| v > img.width())
        || (y as u32)
            .checked_add(h as u32)
            .is_none_or(|v| v > img.height())
    {
        return Err("invalid detection bounds".into());
    }
    let crop = image::imageops::crop_imm(&img, x as u32, y as u32, w as u32, h as u32).to_image();
    let mut output = Cursor::new(Vec::new());
    image::DynamicImage::ImageRgb8(crop)
        .write_to(&mut output, image::ImageFormat::Jpeg)
        .map_err(|_| "image encoding failed")?;
    Ok(output.into_inner())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn requires_a_human_label_including_false_positives() {
        assert!(is_evaluation_label(Some("false_positive")));
        assert!(is_evaluation_label(Some("mike")));
        assert!(is_evaluation_label(Some("chatora")));
        assert!(is_evaluation_label(Some("both")));
        assert!(!is_evaluation_label(None));
        assert!(!is_evaluation_label(Some("other")));
    }
    #[test]
    fn crops_only_valid_bounds() {
        let img = image::DynamicImage::new_rgb8(20, 10);
        let mut data = Cursor::new(Vec::new());
        img.write_to(&mut data, image::ImageFormat::Jpeg).unwrap();
        let crop = crop_jpeg(data.get_ref(), 2, 1, 5, 4).unwrap();
        let decoded = image::load_from_memory(&crop).unwrap();
        assert_eq!((decoded.width(), decoded.height()), (5, 4));
        assert!(crop_jpeg(data.get_ref(), 19, 0, 2, 1).is_err());
        assert!(crop_jpeg(data.get_ref(), -1, 0, 2, 1).is_err());
    }
}
