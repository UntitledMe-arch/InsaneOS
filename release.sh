
#!/usr/bin/env bash

set -e

clear

echo "================================"
echo "       InsaneOS Release"
echo "================================"
echo

command -v gh >/dev/null 2>&1 || {
    echo "Error: GitHub CLI (gh) is not installed."
    exit 1
}

gh auth status >/dev/null 2>&1 || {
    echo "Error: You are not logged into GitHub CLI."
    exit 1
}

read -rp "Release tag: " TAG
[[ -n "$TAG" ]] || {
    echo "Error: Tag cannot be empty."
    exit 1
}

read -rp "Release title: " TITLE
[[ -n "$TITLE" ]] || TITLE="$TAG"

echo
echo "Release notes (type EOF on a new line to finish):"
NOTES=""

while IFS= read -r LINE; do
    [[ "$LINE" == "EOF" ]] && break
    NOTES+="$LINE"$'\n'
done

echo
read -rp "Mark as draft? [y/N]: " DRAFT
read -rp "Mark as prerelease? [Y/n]: " PRERELEASE
PRERELEASE=${PRERELEASE:-Y}

read -rp "Mark as latest release? [Y/n]: " LATEST
LATEST=${LATEST:-Y}

ARGS=()

[[ "$DRAFT" =~ ^[Yy]$ ]] && ARGS+=(--draft)
[[ "$PRERELEASE" =~ ^[Yy]$ ]] && ARGS+=(--prerelease)

if [[ "$LATEST" =~ ^[Nn]$ ]]; then
    ARGS+=(--latest=false)
else
    ARGS+=(--latest)
fi

echo
echo "================================"
echo "         Release Preview"
echo "================================"
echo "Tag:       $TAG"
echo "Title:     $TITLE"
echo "Draft:     $DRAFT"
echo "Prerelease: $PRERELEASE"
echo
echo "Notes:"
echo "$NOTES"
echo "================================"
echo

read -rp "Create this release? [y/N]: " CONFIRM
[[ "$CONFIRM" =~ ^[Yy]$ ]] || {
    echo "Cancelled."
    exit 0
}

gh release create "$TAG" \
    --title "$TITLE" \
    --notes "$NOTES" \
    "${ARGS[@]}"

echo
echo "Release created successfully!"
gh release view "$TAG"
