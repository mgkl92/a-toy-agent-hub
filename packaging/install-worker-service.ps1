# Installs agent_worker as a Windows service wrapped by NSSM.
Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Show-Usage {
  Write-Output @"
Usage: install-worker-service.ps1 [options] [--] [agent_worker args...]

Register agent_worker as a Windows service through the NSSM service wrapper.
Arguments after the installer options are passed to agent_worker; the script
adds the "run" subcommand. NSSM must be on PATH or supplied with --nssm.

Installer options:
  --dry-run            Print the planned configuration and exit without changes
  --binary PATH        Worker executable (default: agent_worker.exe next to script)
  --nssm PATH          NSSM executable (default: nssm.exe on PATH)
  --service-name NAME  Windows service name (default: AgentHubWorker)
  --working-dir PATH   Working directory (default: %ProgramData%\AgentHub)
  --                   End installer options
  -h, --help           Show this help
"@
}

function Fail([string]$Message) {
  [Console]::Error.WriteLine("error: $Message")
  exit 1
}

function Quote-ProcessArgument([string]$Value) {
  if ($Value.Length -eq 0) {
    return '""'
  }
  if ($Value -notmatch '[\s"]') {
    return $Value
  }
  $builder = New-Object System.Text.StringBuilder
  [void]$builder.Append('"')
  $backslashes = 0
  foreach ($character in $Value.ToCharArray()) {
    if ($character -eq [char]'\') {
      $backslashes++
    } elseif ($character -eq [char]'"') {
      if ($backslashes -gt 0) {
        [void]$builder.Append([char]'\', $backslashes * 2 + 1)
        $backslashes = 0
      } else {
        [void]$builder.Append([char]'\')
      }
      [void]$builder.Append([char]'"')
    } else {
      if ($backslashes -gt 0) {
        [void]$builder.Append([char]'\', $backslashes)
        $backslashes = 0
      }
      [void]$builder.Append($character)
    }
  }
  if ($backslashes -gt 0) {
    [void]$builder.Append([char]'\', $backslashes * 2)
  }
  [void]$builder.Append('"')
  return $builder.ToString()
}

$dryRun = $false
$serviceName = "AgentHubWorker"
$nssmPath = "nssm.exe"
$binaryPath = Join-Path $PSScriptRoot "agent_worker.exe"
$programData = if ($env:ProgramData) { $env:ProgramData } else { "C:\ProgramData" }
$workingDir = Join-Path $programData "AgentHub"
$allArgs = @($args)
$workerArgs = New-Object System.Collections.Generic.List[string]
$index = 0

while ($index -lt $allArgs.Count) {
  $argument = [string]$allArgs[$index]
  if ($argument -eq "--dry-run") {
    $dryRun = $true
    $index++
  } elseif ($argument -eq "--binary") {
    if ($index + 1 -ge $allArgs.Count) { Fail "--binary requires a path" }
    $binaryPath = [string]$allArgs[$index + 1]
    $index += 2
  } elseif ($argument -eq "--nssm") {
    if ($index + 1 -ge $allArgs.Count) { Fail "--nssm requires a path" }
    $nssmPath = [string]$allArgs[$index + 1]
    $index += 2
  } elseif ($argument -eq "--service-name") {
    if ($index + 1 -ge $allArgs.Count) { Fail "--service-name requires a value" }
    $serviceName = [string]$allArgs[$index + 1]
    $index += 2
  } elseif ($argument -eq "--working-dir") {
    if ($index + 1 -ge $allArgs.Count) { Fail "--working-dir requires a path" }
    $workingDir = [string]$allArgs[$index + 1]
    $index += 2
  } elseif ($argument -eq "--") {
    $index++
    while ($index -lt $allArgs.Count) {
      $workerArgs.Add([string]$allArgs[$index])
      $index++
    }
  } elseif ($argument -eq "-h" -or $argument -eq "--help") {
    Show-Usage
    exit 0
  } else {
    while ($index -lt $allArgs.Count) {
      $workerArgs.Add([string]$allArgs[$index])
      $index++
    }
  }
}

if ($serviceName -notmatch '^[A-Za-z0-9][A-Za-z0-9._-]*$') {
  Fail "invalid service name: $serviceName"
}

$binaryFull = [System.IO.Path]::GetFullPath($binaryPath)
if (-not (Test-Path -LiteralPath $binaryFull -PathType Leaf)) {
  Fail "worker executable not found: $binaryFull"
}
$workingFull = [System.IO.Path]::GetFullPath($workingDir)
$logDirectory = Join-Path $workingFull "logs"

$parameterList = New-Object System.Collections.Generic.List[string]
$parameterList.Add("run")
foreach ($workerArgument in $workerArgs) {
  $parameterList.Add((Quote-ProcessArgument $workerArgument))
}
$appParameters = $parameterList -join " "

if ($dryRun) {
  Write-Output "ServiceName: $serviceName"
  Write-Output "NssmPath: $nssmPath"
  Write-Output "BinaryPath: $binaryFull"
  Write-Output "AppParameters: $appParameters"
  Write-Output "WorkingDirectory: $workingFull"
  Write-Output "LogDirectory: $logDirectory"
  exit 0
}

$nssmExecutable = $null
if (Test-Path -LiteralPath $nssmPath -PathType Leaf) {
  $nssmExecutable = (Resolve-Path -LiteralPath $nssmPath).Path
} else {
  $nssmCommand = Get-Command $nssmPath -ErrorAction SilentlyContinue
  if ($null -eq $nssmCommand) {
    Fail "nssm executable not found: $nssmPath"
  }
  $nssmExecutable = $nssmCommand.Source
}

if ($null -ne (Get-Service -Name $serviceName -ErrorAction SilentlyContinue)) {
  Fail "service already exists: $serviceName (remove it with nssm remove first)"
}

New-Item -ItemType Directory -Path $workingFull -Force | Out-Null
New-Item -ItemType Directory -Path $logDirectory -Force | Out-Null

function Invoke-Nssm([string[]]$NssmArguments) {
  & $nssmExecutable @NssmArguments
  if ($LASTEXITCODE -ne 0) {
    Fail "nssm failed with exit code ${LASTEXITCODE}: $($NssmArguments -join ' ')"
  }
}

Invoke-Nssm @("install", $serviceName, $binaryFull, $appParameters)
Invoke-Nssm @("set", $serviceName, "AppDirectory", $workingFull)
Invoke-Nssm @("set", $serviceName, "AppStdout", (Join-Path $logDirectory "worker.out.log"))
Invoke-Nssm @("set", $serviceName, "AppStderr", (Join-Path $logDirectory "worker.err.log"))
Invoke-Nssm @("set", $serviceName, "AppRotateFiles", "1")
Invoke-Nssm @("set", $serviceName, "AppExit", "Default", "Restart")
Invoke-Nssm @("set", $serviceName, "AppRestartDelay", "5000")
Invoke-Nssm @("set", $serviceName, "Start", "SERVICE_AUTO_START")
Invoke-Nssm @("start", $serviceName)
Write-Output "Installed service ${serviceName} using ${nssmExecutable}"
