#!/usr/bin/env bash
set -euo pipefail

: "${CI_API_V4_URL:?}" "${CI_PROJECT_ID:?}" "${CI_JOB_ID:?}" "${CI_JOB_TOKEN:?}"
: "${CI_COMMIT_TAG:?}" "${CI_COMMIT_REF_SLUG:?}"

target_list=$(make --no-print-directory targets)
mapfile -t targets <<< "$target_list"
files=()
for target in "${targets[@]}"; do
    for name in "wifi-relay-${target}.bin" "wifi-relay-${target}-factory.bin"; do
        if [[ ! -s "dist/$name" ]]; then
            printf 'Missing firmware: dist/%s\n' "$name" >&2
            exit 1
        fi
        files+=("$name")
    done
done

project_url="${CI_API_V4_URL%/}/projects/$CI_PROJECT_ID"
tag_uri=$(jq -nr --arg tag "$CI_COMMIT_TAG" '$tag | @uri')
release_url="$project_url/releases/$tag_uri"
# Each publishing job has its own package version, including when a job is retried.
package_url="$project_url/packages/generic/wifi-relay/0.0.${CI_JOB_ID}-tag-${CI_COMMIT_REF_SLUG}"
response=$(mktemp)
trap 'rm -f -- "$response"' EXIT

request() {
    local method=$1 url=$2 status
    shift 2
    status=$(printf 'JOB-TOKEN: %s\n' "$CI_JOB_TOKEN" |
        curl --disable --header @- --silent --show-error --connect-timeout 10 --max-time 120 \
            --request "$method" --output "$response" --write-out '%{http_code}' "$@" "$url") || return 1
    case "$status" in
        2??) return 0 ;;
        404) [[ "$method" == GET ]] && return 3 ;;
    esac
    printf 'GitLab request failed: %s %s (HTTP %s)\n' "$method" "$url" "$status" >&2
    return 1
}

current_links=
if request GET "$release_url"; then
    current_links=$(jq -ce '.assets.links | arrays' "$response")
else
    status=$?
    ((status == 3)) || exit "$status"
fi

for name in "${files[@]}"; do
    request PUT "$package_url/$name" --upload-file "dist/$name"
done
links=$(printf '%s\n' "${files[@]}" | jq -Rsc --arg package_url "$package_url" \
    'split("\n")[:-1] | map({name: ., url: ($package_url + "/" + .), link_type: "package"})')

if [[ -z "$current_links" ]]; then
    payload=$(jq -cn --arg tag "$CI_COMMIT_TAG" --argjson links "$links" \
        '{tag_name: $tag, name: $tag, assets: {links: $links}}')
    request POST "$project_url/releases" --header 'Content-Type: application/json' --data "$payload"
    exit
fi

while IFS= read -r payload; do
    name=$(jq -r '.name' <<< "$payload")
    link_id=$(jq -r --arg name "$name" \
        '.[] | select(.name == $name) | .id' <<< "$current_links")
    link_url="$release_url/assets/links"
    if [[ -n "$link_id" ]]; then
        request PUT "$link_url/$link_id" --header 'Content-Type: application/json' --data "$payload"
    else
        request POST "$link_url" --header 'Content-Type: application/json' --data "$payload"
    fi
done < <(jq -c '.[]' <<< "$links")
