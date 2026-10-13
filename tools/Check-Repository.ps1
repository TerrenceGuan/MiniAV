$ErrorActionPreference = "Stop"

$repositoryRoot = Split-Path -Parent $PSScriptRoot
$trackedFiles = @(& git -C $repositoryRoot ls-files)

if($LASTEXITCODE -ne 0)
{
    exit $LASTEXITCODE
}

$failures = [System.Collections.Generic.List[string]]::new()
$forbiddenNames = @("imgui.ini", ".env", "id_rsa", "id_ed25519")
$secretPattern =
    '(?i)(api[_-]?key|secret|token|password|passwd)\s*[:=]\s*["''][^"'']{8,}'
$absolutePathPattern =
    '(?i)([A-Z]:\\Users\\[^\\\s]+|/home/[^/\s]+|/Users/[^/\s]+)'

foreach($relativePath in $trackedFiles)
{
    if($relativePath -eq "tools/Check-Repository.ps1")
    {
        continue
    }

    $fullPath = Join-Path $repositoryRoot $relativePath

    if(-not (Test-Path -LiteralPath $fullPath -PathType Leaf))
    {
        continue
    }

    $file = Get-Item -LiteralPath $fullPath

    if($file.Length -gt 20MB)
    {
        $failures.Add("Tracked file exceeds 20 MiB: $relativePath")
    }

    if($forbiddenNames -contains $file.Name)
    {
        $failures.Add("Forbidden generated or secret file is tracked: $relativePath")
    }

    if($file.Extension -in @(
        ".cpp", ".h", ".md", ".txt", ".cmake", ".yml", ".yaml", ".ps1") -or
       $file.Name -in @("CMakeLists.txt", ".gitignore", ".clang-format", ".clangd"))
    {
        $text = Get-Content -LiteralPath $fullPath -Raw -ErrorAction SilentlyContinue

        if($text -match $secretPattern)
        {
            $failures.Add("Suspicious credential-like text: $relativePath")
        }

        if($text -match $absolutePathPattern)
        {
            $failures.Add("Absolute personal path: $relativePath")
        }
    }
}

if($failures.Count -gt 0)
{
    $failures | ForEach-Object { Write-Error $_ }
    exit 1
}

Write-Output "Repository scan passed for $($trackedFiles.Count) tracked files."
