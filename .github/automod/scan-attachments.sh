#!/usr/bin/env bash
# Scans files attached to an issue or comment, inside the throwaway Actions runner. Nothing is ever run,
# opened as code, imported or installed from them: files are downloaded, listed, unpacked to a scratch folder
# with 7-Zip, scanned by ClamAV and read as bytes/text by scan_files.py.
#
# Only GitHub's own attachment URLs (github.com/user-attachments/files/..., github.com/<owner>/<repo>/files/...)
# are fetched; links to other sites are judged by automod.js from their text and never downloaded.
#
# Usage: scan-attachments.sh '<json array of urls>' <out.json>
set -uo pipefail

urls_json="$1"
out="$2"
here="$(cd "$(dirname "$0")" && pwd)"
work="$(mktemp -d)"
findings="$(mktemp)"   # outside $work, so the scan does not read its own notes
: > "$findings"

note() {  # note <sev 1-3> <file> <rule> <detail>
  jq -cn --argjson sev "$1" --arg file "$2" --arg rule "$3" --arg detail "$4" \
    '{sev:$sev,file:$file,rule:$rule,detail:$detail}' >> "$findings"
}

MAX_BYTES=$((100 * 1024 * 1024))       # per download
MAX_UNPACKED=$((2 * 1024 * 1024 * 1024))  # zip bomb guard
MAX_ENTRIES=20000

i=0
for url in $(jq -r '.[]' <<<"$urls_json"); do
  i=$((i + 1))
  if ! [[ "$url" =~ ^https://github\.com/(user-attachments/files|[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+/files)/[0-9]+/[^/[:space:]]+$ ]]; then
    echo "skip (not a GitHub attachment): $url"; continue
  fi
  name="$(basename "$url")"
  name="${name//[^A-Za-z0-9._-]/_}"
  dir="$work/$i"; mkdir -p "$dir/unpacked"
  echo "::group::attachment $i: $name"
  if ! curl -sSfL --proto '=https' --proto-redir '=https' --max-redirs 5 --max-filesize "$MAX_BYTES" \
       --retry 2 -o "$dir/$name" "$url"; then
    echo "download failed"; note 1 "$name" "download-failed" ""; echo "::endgroup::"; continue
  fi
  echo "sha256: $(sha256sum "$dir/$name" | cut -d' ' -f1)  size: $(stat -c %s "$dir/$name")  type: $(file -b "$dir/$name")"

  # Archives: list first (size + entry count, encryption), unpack only if it is sane. Two levels deep at most.
  unpack() {  # unpack <archive> <dest> <depth>
    local arc="$1" dest="$2" depth="$3" listing total entries
    listing="$(7z l -slt -p- -- "$arc" 2>&1)" || true
    if grep -qiE 'Wrong password|Encrypted = \+|Can not open encrypted archive' <<<"$listing"; then
      note 3 "$(basename "$arc")" "encrypted-archive" "password-protected archives are the usual way to slip malware past scanners"
      return
    fi
    total="$(awk -F' = ' '/^Size = /{s+=$2} END{print s+0}' <<<"$listing")"
    entries="$(grep -c '^Path = ' <<<"$listing" || true)"
    if (( total > MAX_UNPACKED || entries > MAX_ENTRIES )); then
      note 3 "$(basename "$arc")" "archive-bomb" "unpacked size $total bytes, $entries entries"; return
    fi
    # -snl: store symlinks as links (never follow them out of the folder); -y: no prompts.
    7z x -y -snl -p- -o"$dest" -- "$arc" > /dev/null 2>&1 || note 1 "$(basename "$arc")" "unpack-error" ""
    if (( depth < 2 )); then
      while IFS= read -r -d '' inner; do
        mkdir -p "$inner.unpacked"; unpack "$inner" "$inner.unpacked" $((depth + 1))
      done < <(find "$dest" -type f -regextype posix-extended -iregex '.*\.(zip|7z|rar|tar|gz|tgz|xz|bz2|cab|iso)$' -print0)
    fi
  }
  if 7z l -p- -- "$dir/$name" > /dev/null 2>&1 || grep -qiE '\.(zip|7z|rar|tar|gz|tgz|xz|bz2|cab|iso)$' <<<"$name"; then
    unpack "$dir/$name" "$dir/unpacked" 1
  fi
  echo "::endgroup::"
done

# ClamAV over everything (archives and their unpacked contents). Signatures were refreshed by the workflow.
if command -v clamscan > /dev/null; then
  clamscan -r -i --no-summary --max-filesize=200M --max-scansize=1000M --alert-encrypted=yes "$work" 2>/dev/null \
    | sed -n 's/^\(.*\): \(.*\) FOUND$/\1\t\2/p' \
    | while IFS=$'\t' read -r path sig; do note 3 "${path#"$work"/}" "clamav" "$sig"; done
fi

# Byte/text checks: executables, scripts, unexpected file types, prompt injection, hidden text.
python3 -I "$here/scan_files.py" "$work" >> "$findings"

jq -s '.' "$findings" > "$out"
echo "findings:"; jq -r '.[] | "\(.sev) \(.file) \(.rule) \(.detail)"' "$out"
rm -rf "$work" "$findings"
