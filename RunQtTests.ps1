param (
    [Parameter(ValueFromRemainingArguments=$true)]
    [string[]]$TestExe
)

$envFile = Join-Path $PSScriptRoot ".github.env.ps1"
if (Test-Path $envFile) {
    . $envFile
} else {
    Write-Error "Missing .github.env.ps1"
    exit 1
}

$fullVerboseLog = "verbose.log"
$failLog       = "failed_tests.log"

"" | Out-File $fullVerboseLog
"" | Out-File $failLog

$failedTests = @()

# GitHub config
$githubToken = $env:GITHUB_TOKEN
$repo        = $env:GITHUB_REPO
$githubApi   = $env:GITHUB_API ?? "https://api.github.com"

if (-not $githubToken -or -not $repo) {
    Write-Error "GITHUB_TOKEN or GITHUB_REPO not set."
    exit 1
}

$headers = @{
    Authorization = "Bearer $githubToken"
    Accept        = "application/vnd.github+json"
    "User-Agent"  = "qt-test-runner"
}

$commitId = (& git rev-parse --short HEAD 2>$null) -replace "`n",""
if (-not $commitId) { $commitId = "unknown" }

# Detect test executables
if ($TestExe -and $TestExe.Count -gt 0) {
    $testExecutables = @()
    foreach ($exe in $TestExe) {
        if (-not (Test-Path $exe)) {
            Write-Error "Test executable '$exe' not found!"
            exit 1
        }
        $testExecutables += $exe
    }
} else {
    # Search for test executables in build directory
    # Support both simple "build/tests" and Qt Creator-style "build/Desktop_*/tests"
    # Also search in Debug/Release subdirectories which are common in Windows builds
    $testExecutables = @()
    $qtCreatorDirs = @()
    $searchedPaths = @()
    
    # Search in standard CMake build directory
    $standardPath = Join-Path $PSScriptRoot "build" "tests"
    $searchedPaths += $standardPath
    if (Test-Path $standardPath) {
        $testExecutables += Get-ChildItem -Path $standardPath -Filter "test_*.exe" -ErrorAction SilentlyContinue | Select-Object -ExpandProperty FullName
        
        # Also check Debug and Release subdirectories
        foreach ($config in @("Debug", "Release", "RelWithDebInfo", "MinSizeRel")) {
            $configPath = Join-Path $standardPath $config
            $searchedPaths += $configPath
            if (Test-Path $configPath) {
                $testExecutables += Get-ChildItem -Path $configPath -Filter "test_*.exe" -ErrorAction SilentlyContinue | Select-Object -ExpandProperty FullName
            }
        }
    }
    
    # Search in Qt Creator build directories (Desktop_*)
    $buildDir = Join-Path $PSScriptRoot "build"
    if (Test-Path $buildDir) {
        $qtCreatorDirs = Get-ChildItem -Path $buildDir -Directory -Filter "Desktop_*" -ErrorAction SilentlyContinue
        foreach ($dir in $qtCreatorDirs) {
            $testsPath = Join-Path $dir.FullName "tests"
            $searchedPaths += $testsPath
            if (Test-Path $testsPath) {
                # Search directly in tests directory
                $testExecutables += Get-ChildItem -Path $testsPath -Filter "test_*.exe" -ErrorAction SilentlyContinue | Select-Object -ExpandProperty FullName
                
                # Also check Debug and Release subdirectories
                foreach ($config in @("Debug", "Release", "RelWithDebInfo", "MinSizeRel")) {
                    $configPath = Join-Path $testsPath $config
                    $searchedPaths += $configPath
                    if (Test-Path $configPath) {
                        $testExecutables += Get-ChildItem -Path $configPath -Filter "test_*.exe" -ErrorAction SilentlyContinue | Select-Object -ExpandProperty FullName
                    }
                }
            }
        }
    }
    
    if ($testExecutables.Count -eq 0) {
        Write-Error "No test executables (test_*.exe) found in build directories. Searched: $($searchedPaths -join ', ')"
        exit 1
    }
    
    Write-Host "Found $($testExecutables.Count) test executable(s)"
}

# Execute test classes (one executable per class) in parallel, bounded by CPU count.
$maxParallel = [Math]::Max(1, [Environment]::ProcessorCount)
if ($env:USAGI_TEST_JOBS) { $maxParallel = [int]$env:USAGI_TEST_JOBS }
$tempDir = Join-Path ([System.IO.Path]::GetTempPath()) ("usagi-tests-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $tempDir -Force | Out-Null

$queue = [System.Collections.Queue]::new()
foreach ($exe in $testExecutables) { $queue.Enqueue($exe) }
$running = @()
$completed = @()

while ($queue.Count -gt 0 -or $running.Count -gt 0) {
    while ($running.Count -lt $maxParallel -and $queue.Count -gt 0) {
        $exe = $queue.Dequeue()
        $exeName = Split-Path $exe -Leaf
        $stdout = Join-Path $tempDir ($exeName + ".out.txt")
        $stderr = Join-Path $tempDir ($exeName + ".err.txt")
        $p = Start-Process -FilePath $exe -ArgumentList @('-v2') -NoNewWindow -PassThru -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        $null = $p.Handle
        $running += [PSCustomObject]@{ Exe = $exe; Name = $exeName; StdOut = $stdout; StdErr = $stderr; Process = $p }
    }
    $stillRunning = @()
    foreach ($r in $running) {
        if ($r.Process.HasExited) {
            $r.Process.WaitForExit()
            $r | Add-Member -NotePropertyName ExitCode -NotePropertyValue $r.Process.ExitCode -Force
            $completed += $r
        } else {
            $stillRunning += $r
        }
    }
    $running = $stillRunning
    if ($running.Count -gt 0) { Start-Sleep -Milliseconds 50 }
}

foreach ($r in ($completed | Sort-Object Name)) {
    $exeName = $r.Name
    Write-Host "=== $exeName ==="
    $output = @()
    if (Test-Path $r.StdOut) { $output += Get-Content $r.StdOut }
    if (Test-Path $r.StdErr) { $output += Get-Content $r.StdErr }
    if ($output.Count -gt 0) { $output | Out-File $fullVerboseLog -Append }

    $failedFunctions = @()
    foreach ($line in $output) {
        if ($line -match "FAIL!\s*:\s*[^:]+::([^\s(]+)") {
            $failedFunctions += $Matches[1]
        }
    }
    if ($r.ExitCode -ne 0 -or $failedFunctions.Count -gt 0 -or ($output -match "FAIL!")) {
        if ($failedFunctions.Count -eq 0) { $failedFunctions = @("(suite)") }
        foreach ($test in ($failedFunctions | Select-Object -Unique)) {
            Write-Host "[FAIL] $exeName :: $test"
            $failedTests += [PSCustomObject]@{
                Executable = $exeName
                Test       = $test
                Output     = ($output -join "`n")
            }
        }
    } else {
        Write-Host "[PASS] $exeName"
    }
}
Remove-Item -Recurse -Force $tempDir -ErrorAction SilentlyContinue

if ($failedTests.Count -eq 0) {
    Write-Host "All tests passed. No GitHub issue created."
    exit 0
}

# ===== WRITE FAILED TESTS LOG =====

"=== FAILED TESTS SUMMARY ===`n" | Out-File $failLog

foreach ($f in $failedTests) {
    "$($f.Executable) :: $($f.Test)" | Out-File $failLog -Append
}

"`n=== FAILED TEST LOGS ===`n" | Out-File $failLog -Append

foreach ($f in $failedTests) {
    "----- $($f.Executable) :: $($f.Test) -----" | Out-File $failLog -Append
    $f.Output | Out-File $failLog -Append
    "" | Out-File $failLog -Append
}

# ===== CREATE GITHUB ISSUE =====

$summaryLines = $failedTests | ForEach-Object {
    "- **$($_.Executable)** :: $($_.Test)"
}

$issueBody = @"
## Test Failures Detected

Commit: $commitId

The following tests failed during automated execution:

$($summaryLines -join "`n")

Logs for each test are posted as follow-up comments.
"@

$issuePayload = @{
    title = "[FAIL] Automated test failures ($(Get-Date -Format 'yyyy-MM-dd HH:mm'))"
    body  = $issueBody
} | ConvertTo-Json -Depth 5

$issue = Invoke-RestMethod `
    -Method POST `
    -Uri "$githubApi/repos/$repo/issues" `
    -Headers $headers `
    -Body $issuePayload

$issueNumber = $issue.number
Write-Host "Created GitHub issue #$issueNumber"

# ===== POST ONE COMMENT PER FAILED TEST =====

foreach ($f in $failedTests) {

    $commentBody = @"
### $($f.Executable) :: $($f.Test)

---- LOG START ----
$($f.Output)
---- LOG END ----
"@

    $null = Invoke-RestMethod `
    -Method POST `
    -Uri "$githubApi/repos/$repo/issues/$issueNumber/comments" `
    -Headers $headers `
    -Body (@{ body = $commentBody } | ConvertTo-Json -Depth 5)
}

Write-Host "Done. Logs written, issue populated."
