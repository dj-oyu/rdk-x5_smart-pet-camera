#!/bin/bash
# Comic JPEG → AI Pyramid Pro 自動同期
# inotifywait で comics/ ディレクトリを監視し、rsync で転送 (送信後に手元から削除)
# 送れなかった画像は手元に残し、起動時と定期的な再送で回収する
# メタデータ (bbox, pet_id等) は Go → POST /api/photos/ingest で直接送信
# Usage: systemctl start comic-sync (systemdで自動起動)
#        sync-comics.sh --sweep-once   未送信分を1回だけ再送して終了

set -euo pipefail

WATCH_DIR="${RECORDING_PATH:-./recordings}/comics"
REMOTE_HOST="${PET_ALBUM_HOST:?PET_ALBUM_HOST is required}"
REMOTE_DIR="${PET_ALBUM_PHOTOS_DIR:-/app/smart-pet-camera/src/ai-pyramid/data/photos}"
REMOTE="${REMOTE_HOST}:${REMOTE_DIR}/"
LOG_TAG="comic-sync"
# 1枚ごとにアルバム側で VLM が走るため、再送は少しずつ行う
SWEEP_SEC="${COMIC_SYNC_SWEEP_SEC:-300}"
SWEEP_BATCH="${COMIC_SYNC_SWEEP_BATCH:-30}"
export RSYNC_RSH="${RSYNC_RSH:-ssh -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=10 -o ServerAliveCountMax=3}"

mkdir -p "$WATCH_DIR"

log() { logger -t "$LOG_TAG" -p "user.$1" -- "$2"; }

# rsync のエラーを1行にまとめる
oneline() { tr '\n' ' ' <<<"$1" | cut -c1-300; }

send_new() {
  local file="$1" err
  # comic JPEGのみ対象 (メタデータはAPI経由で送信済み)
  case "$file" in
    comic_*.jpg|comic_*.JPG) ;;
    *) return 0 ;;
  esac
  [ -f "$WATCH_DIR/$file" ] || return 0

  if err=$(rsync -a --remove-source-files "$WATCH_DIR/$file" "$REMOTE" 2>&1); then
    log info "OK: $file"
  else
    log err "Failed, will resend: $file: $(oneline "$err")"
  fi
}

sweep() {
  local pending missing batch total count err
  # 書き込み中のファイルを避けるため、更新から1分以上経ったものだけ
  pending=$(find "$WATCH_DIR" -maxdepth 1 -type f \( -name 'comic_*.jpg' -o -name 'comic_*.JPG' \) \
    -mmin +1 -printf '%f\n' | sort)
  [ -n "$pending" ] || return 0

  # アルバムに既にある画像は送らず、手元からも消さない
  if ! missing=$(rsync -an --ignore-existing --files-from=- --out-format='%n' \
    "$WATCH_DIR/" "$REMOTE" <<<"$pending" 2>&1); then
    log err "Resend check failed ($(wc -l <<<"$pending") local files): $(oneline "$missing")"
    return 1
  fi
  missing=$(grep '^comic_' <<<"$missing" || true)
  [ -n "$missing" ] || return 0

  total=$(wc -l <<<"$missing")
  batch=$(sed -n "1,${SWEEP_BATCH}p" <<<"$missing")
  count=$(wc -l <<<"$batch")
  if err=$(rsync -a --ignore-existing --remove-source-files --files-from=- \
    "$WATCH_DIR/" "$REMOTE" <<<"$batch" 2>&1); then
    log info "Resent $count, $((total - count)) remaining"
  else
    log err "Resend failed ($total unsent): $(oneline "$err")"
    return 1
  fi
}

if [ "${1:-}" = "--sweep-once" ]; then
  sweep
  exit
fi

log info "Watching $WATCH_DIR → $REMOTE"

inotifywait -m -q -e close_write -e moved_to --format '%f' "$WATCH_DIR" | {
  next_sweep=$SECONDS
  while true; do
    remaining=$((next_sweep - SECONDS))
    if [ "$remaining" -le 0 ]; then
      sweep || true
      next_sweep=$((SECONDS + SWEEP_SEC))
      continue
    fi
    if read -r -t "$remaining" file; then
      send_new "$file"
    elif [ $? -le 128 ]; then
      # タイムアウト (>128) ではなく EOF: 監視が止まったので systemd に再起動させる
      log err "inotifywait exited"
      exit 1
    fi
  done
}
