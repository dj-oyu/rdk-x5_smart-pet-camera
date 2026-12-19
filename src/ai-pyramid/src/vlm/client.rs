use super::VlmConfig;
use super::observations::{Observation, select_observations};
use super::parser::{
    VlmResponse, extract_json_object, normalize_behavior, parse_cat_presence, parse_vlm_response,
    strip_arabic, strip_think,
};
use base64::Engine;
use serde::{Deserialize, Serialize};
use std::io::Cursor;
use std::path::Path;

const VLM_SYSTEM_PROMPT: &str = "You are a pet camera observer. Output one JSON object with exactly three keys: \
cat, caption, behavior. \
cat: true ONLY if a real cat (domestic feline) is clearly visible; \
false if the frame shows a dog, person, object, empty room, or no cat. \
caption: one detailed English sentence (15-25 words) describing the main subject and surroundings. \
Use only English letters, numbers, and standard punctuation — never Arabic, Chinese, or other non-Latin characters. \
behavior: one of EXACTLY these eight values: eating, drinking, sleeping, playing, resting, moving, grooming, other. \
If cat is false, behavior MUST be \"other\". \
CRITICAL: Every string value MUST be in double quotes. No bbox. No arrays. No markdown.";

const VLM_PROMPT: &str = "/no_think\n\
Examples:\n\
{\"cat\": true, \"caption\": \"A black-and-white tabby cat sleeps curled up on a beige sofa beside a folded blanket near a sunlit window.\", \"behavior\": \"sleeping\"}\n\
{\"cat\": false, \"caption\": \"A golden retriever stands on grass in a sunny park; no cat is present.\", \"behavior\": \"other\"}\n\
{\"cat\": false, \"caption\": \"Empty living room with a couch and TV; no animal visible.\", \"behavior\": \"other\"}\n\
{\"cat\": true, \"caption\": \"A calico cat crouches on a tile floor lapping water from a stainless steel bowl beside an open closet door.\", \"behavior\": \"drinking\"}\n\n\
Output JSON for this frame (remember: cat only true for cats, behavior must be one of the eight allowed values, all strings in double quotes):";

const DAY_SUMMARY_SYSTEM: &str = "あなたはペットカメラの観察記録を要約するアシスタントです。\
ユーザーから、1日分の猫の観察記録（時刻付き、英語の短文）が渡されます。\
次の規則に厳密に従って、自然な日本語で要約してください。\n\
1. 出力は日本語の文 2 文のみ。箇条書き・見出し・記号・コードブロック・JSON は禁止。\n\
2. 日本語のみで書く。中国語・英語・ローマ字・アラビア文字・その他の非日本語文字を混ぜない。\n\
3. 観察記録にない時刻・行動・場所・人物・猫の名前を作らない。\n\
4. 観察が 1〜2 件のときは、パターンや傾向ではなくその場面だけを淡々と書く。\n\
5. 猫は「猫」と呼ぶ。";

const DAY_SUMMARY_USER_SUFFIX: &str = "上記の観察のみに基づき、日本語で 2 文だけ要約してください。";

const DAY_SUMMARY_OBS_LIMIT: usize = 25;
const CAT_PRESENCE_PROMPT: &str = "This image is a four-panel sequence from a pet camera. \
Is a real domestic cat visibly present in at least one of the four panels? \
Inspect every panel. Reply only YES or NO.";
const MINICPM_CAPTION_PROMPT: &str = "Inspect all four panels. Describe what is visible in one plain \
English sentence. On a separate line write Behavior: followed by one of eating, drinking, sleeping, \
playing, resting, moving, grooming, or other. If no cat is visible, use other.";

pub struct VlmClient {
    config: VlmConfig,
    http: reqwest::Client,
}

#[derive(Serialize)]
struct ChatRequest {
    model: String,
    messages: Vec<Message>,
    max_tokens: u32,
    temperature: f32,
}

#[derive(Serialize)]
struct Message {
    role: String,
    content: Vec<ContentPart>,
}

#[derive(Serialize)]
#[serde(tag = "type")]
enum ContentPart {
    #[serde(rename = "image_url")]
    ImageUrl { image_url: ImageUrlData },
    #[serde(rename = "text")]
    Text { text: String },
}

#[derive(Serialize)]
struct ImageUrlData {
    url: String,
}

#[derive(Deserialize)]
struct ChatResponse {
    choices: Vec<Choice>,
}

#[derive(Deserialize)]
struct Choice {
    message: ChoiceMessage,
}

#[derive(Deserialize)]
struct ChoiceMessage {
    content: String,
}

/// Resize a JPEG to target dimensions and return a data URL with base64 encoding.
/// Writes directly into a pre-allocated String to minimize copies.
fn encode_resized_jpeg(path: &Path, w: u32, h: u32) -> Result<String, String> {
    let img = image::open(path).map_err(|e| format!("image open {}: {e}", path.display()))?;
    let resized = img.resize_exact(w, h, image::imageops::FilterType::Triangle);
    let mut jpeg_buf = Cursor::new(Vec::with_capacity(32 * 1024));
    resized
        .write_to(&mut jpeg_buf, image::ImageFormat::Jpeg)
        .map_err(|e| format!("jpeg encode: {e}"))?;
    Ok(jpeg_data_url(jpeg_buf.get_ref()))
}

fn jpeg_data_url(jpeg: &[u8]) -> String {
    let b64_len = jpeg.len().div_ceil(3) * 4;
    let mut url = String::with_capacity("data:image/jpeg;base64,".len() + b64_len);
    url.push_str("data:image/jpeg;base64,");
    base64::engine::general_purpose::STANDARD.encode_string(jpeg, &mut url);
    url
}

pub(super) fn parse_minicpm_caption(raw: &str, is_valid: bool) -> Result<VlmResponse, String> {
    let text = strip_arabic(&strip_think(raw));
    let mut caption = Vec::new();
    let mut behavior = "other";
    let object = extract_json_object(&text)
        .and_then(|json| serde_json::from_str::<serde_json::Value>(json).ok());
    if let Some(details) = &object {
        if let Some(value) = details.get("caption").and_then(|item| item.as_str()) {
            caption.push(value.trim());
        }
        behavior = details
            .get("behavior")
            .and_then(|item| item.as_str())
            .unwrap_or("other");
    } else {
        for line in text.lines().map(str::trim) {
            if line.is_empty() || line.starts_with("```") {
                continue;
            }
            match line.split_once(':') {
                Some((key, value)) if key.eq_ignore_ascii_case("behavior") => {
                    behavior = value.trim();
                }
                Some((key, value)) if key.eq_ignore_ascii_case("caption") => {
                    caption.push(value.trim());
                }
                _ => caption.push(line),
            }
        }
    }
    let caption = caption.join(" ").trim().to_owned();
    if caption.is_empty() {
        return Err("MiniCPM did not return a caption".into());
    }
    Ok(VlmResponse {
        is_valid,
        caption,
        behavior: if is_valid {
            normalize_behavior(behavior)
        } else {
            "other"
        }
        .into(),
    })
}

impl VlmClient {
    pub fn new(config: VlmConfig) -> Self {
        let http = reqwest::Client::builder()
            .timeout(config.timeout)
            .build()
            .expect("failed to build HTTP client");
        Self { config, http }
    }

    pub async fn analyze(&self, jpeg_path: &Path) -> Result<VlmResponse, String> {
        if self.config.model.contains("MiniCPM-V-4.6") {
            return self.analyze_minicpm(jpeg_path).await;
        }
        // VLM vision encoder uses 384×384 — resize before encoding to save memory & bandwidth.
        // Comic images are 848×496 (~100-300KB) → 384×384 JPEG (~15-30KB).
        let data_url = encode_resized_jpeg(jpeg_path, 384, 384)?;

        let request = ChatRequest {
            model: self.config.model.clone(),
            messages: vec![
                Message {
                    role: "system".into(),
                    content: vec![ContentPart::Text {
                        text: VLM_SYSTEM_PROMPT.into(),
                    }],
                },
                Message {
                    role: "user".into(),
                    content: vec![
                        ContentPart::ImageUrl {
                            image_url: ImageUrlData { url: data_url },
                        },
                        ContentPart::Text {
                            text: VLM_PROMPT.into(),
                        },
                    ],
                },
            ],
            max_tokens: self.config.max_tokens,
            temperature: 0.1,
        };

        let content = self.request_caption(&request).await?;
        parse_vlm_response(&strip_arabic(&content))
    }

    async fn analyze_minicpm(&self, jpeg_path: &Path) -> Result<VlmResponse, String> {
        // Let axllm resize once for the model's native encoder.
        let jpeg = std::fs::read(jpeg_path)
            .map_err(|e| format!("image read {}: {e}", jpeg_path.display()))?;
        let data_url = jpeg_data_url(&jpeg);
        let request = |prompt: &str, max_tokens| ChatRequest {
            model: self.config.model.clone(),
            messages: vec![Message {
                role: "user".into(),
                content: vec![
                    ContentPart::Text {
                        text: prompt.into(),
                    },
                    ContentPart::ImageUrl {
                        image_url: ImageUrlData {
                            url: data_url.clone(),
                        },
                    },
                ],
            }],
            max_tokens,
            temperature: 0.0,
        };
        let answer = self
            .request_caption(&request(CAT_PRESENCE_PROMPT, 96))
            .await?;
        let is_valid = parse_cat_presence(&answer)
            .ok_or_else(|| "MiniCPM did not return a clear cat presence decision".to_string())?;

        let details = self
            .request_caption(&request(MINICPM_CAPTION_PROMPT, 128))
            .await?;
        parse_minicpm_caption(&details, is_valid)
    }

    async fn request_caption(&self, request: &ChatRequest) -> Result<String, String> {
        let url = format!("{}/v1/chat/completions", self.config.base_url);

        // Single retry for transient errors (known ax-llm NoneType issue)
        let mut last_err = String::new();
        for attempt in 0..2 {
            match self.http.post(&url).json(request).send().await {
                Ok(resp) => {
                    if !resp.status().is_success() {
                        let status = resp.status();
                        let body = resp.text().await.unwrap_or_default();
                        last_err = format!("VLM API {status}: {body}");
                        if attempt == 0 {
                            continue;
                        }
                        return Err(last_err);
                    }
                    let chat_resp: ChatResponse = resp
                        .json()
                        .await
                        .map_err(|e| format!("VLM response decode: {e}"))?;

                    let content = chat_resp
                        .choices
                        .into_iter()
                        .next()
                        .map(|choice| choice.message.content)
                        .unwrap_or_default();

                    return Ok(content);
                }
                Err(e) => {
                    last_err = format!("VLM request failed: {e}");
                    if attempt == 0 {
                        continue;
                    }
                }
            }
        }
        Err(last_err)
    }

    /// Summarize a day's observations, optionally with a representative photo.
    ///
    /// `day` must be ordered by capture time (see
    /// `PhotoStore::observations_for_date`). Only a spread-out subset is sent
    /// — see `select_observations` — and each line is prefixed with its `HH:MM`
    /// so the model sees the timeline that the system prompt's "observations
    /// only" rule refers to.
    pub async fn summarize_day(
        &self,
        day: &[Observation],
        photo_path: Option<&Path>,
    ) -> Result<String, String> {
        let selected = select_observations(day, DAY_SUMMARY_OBS_LIMIT);
        let n = selected.len();
        let observations = selected
            .iter()
            // The model reads these as the household's clock, so render local
            // time even though the value is stored in UTC.
            .map(|o| {
                format!(
                    "- {} {}",
                    o.captured_at.with_timezone(&chrono::Local).format("%H:%M"),
                    o.caption
                )
            })
            .collect::<Vec<_>>()
            .join("\n");
        let user_text =
            format!("観察件数: {n}\n観察記録:\n{observations}\n\n{DAY_SUMMARY_USER_SUFFIX}");

        let mut user_content = Vec::new();
        if let Some(path) = photo_path
            && let Ok(data_url) = if self.config.model.contains("MiniCPM-V-4.6") {
                std::fs::read(path)
                    .map(|jpeg| jpeg_data_url(&jpeg))
                    .map_err(|err| err.to_string())
            } else {
                encode_resized_jpeg(path, 384, 384)
            }
        {
            user_content.push(ContentPart::ImageUrl {
                image_url: ImageUrlData { url: data_url },
            });
        }
        user_content.push(ContentPart::Text { text: user_text });

        let request = ChatRequest {
            model: self.config.model.clone(),
            messages: vec![
                Message {
                    role: "system".into(),
                    content: vec![ContentPart::Text {
                        text: DAY_SUMMARY_SYSTEM.into(),
                    }],
                },
                Message {
                    role: "user".into(),
                    content: user_content,
                },
            ],
            max_tokens: self.config.max_tokens,
            temperature: 0.3,
        };

        let url = format!("{}/v1/chat/completions", self.config.base_url);
        // Per-request override of the client-level captioning timeout: this
        // single call carries a whole day of observations, so it needs a far
        // longer budget than one 384x384 frame does.
        let resp = self
            .http
            .post(&url)
            .timeout(self.config.summary_timeout)
            .json(&request)
            .send()
            .await
            .map_err(|e| format!("VLM request failed: {e}"))?;

        if !resp.status().is_success() {
            let status = resp.status();
            let body = resp.text().await.unwrap_or_default();
            return Err(format!("VLM API {status}: {body}"));
        }

        let chat_resp: ChatResponse = resp
            .json()
            .await
            .map_err(|e| format!("VLM response decode: {e}"))?;

        Ok(chat_resp
            .choices
            .first()
            .map(|c| strip_arabic(&strip_think(&c.message.content)))
            .unwrap_or_default())
    }
}
