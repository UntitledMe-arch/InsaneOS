#!/usr/bin/env bash

set -e

cd "$(dirname "$0")"

echo "Updating InsaneOS"

read -rp "Commit message: " message

if [[ -z "$message" ]]; then
    echo "Commit message cannot be empty."
    exit 1
fi

git add -A

if ! git diff --cached --quiet; then
    git commit -m "$message"
else
    echo "Nothing to commit."
fi

git pull --rebase origin main
git push origin main

echo "InsaneOS updated."
