# ============================================================
# save.ps1
#
# Usage:
#   .\save.ps1 "Stage 3.3 - PPP data mode entered"
#
# It will:
#   1. Stage ALL new, modified, and deleted files (respecting .gitignore)
#   2. Commit with your message
#   3. Push to origin/main
# ============================================================

param(
    [Parameter(Mandatory=$true)]
    [string]$Message
)

$ErrorActionPreference = "Stop"

Write-Host ""
Write-Host "===========================================" -ForegroundColor Cyan
Write-Host "  ESP-IDF project: commit and push" -ForegroundColor Cyan
Write-Host "===========================================" -ForegroundColor Cyan
Write-Host ""

# ---- 1. Stage all files ----------------------------------------
Write-Host "[1/4] Staging all changes..." -ForegroundColor Yellow
git add -A

# ---- 2. Show what will be committed ----------------------------
Write-Host ""
Write-Host "[2/4] Files staged for this commit:" -ForegroundColor Yellow
git status --short

# ---- 3. Commit -------------------------------------------------
Write-Host ""
Write-Host "[3/4] Committing..." -ForegroundColor Yellow

# We let git handle the "nothing to commit" error naturally.
# If there is nothing to commit, the script will stop here 
# and show you the git error, preventing the push.
git commit -m $Message

# ---- 4. Push ---------------------------------------------------
Write-Host ""
Write-Host "[4/4] Pushing to origin/main..." -ForegroundColor Yellow
git push origin main

Write-Host ""
Write-Host "===========================================" -ForegroundColor Green
Write-Host "  Done: $Message" -ForegroundColor Green
Write-Host "===========================================" -ForegroundColor Green
Write-Host ""