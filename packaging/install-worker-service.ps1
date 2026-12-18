# Installs agent_worker as a native Windows service (Service Control Manager).
Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Show-Usage {
  Write-Output @"
Usage: install-worker-service.ps1 [options] [--] [agent_worker args...]

Register agent_worker as a native Windows service managed by the Service
Control Manager. Arguments after the installer options are passed to
agent_worker; the script adds the "service" subcommand, the service name and
the working directory.

Installer options:
  --dry-run            Print the planned configuration and exit without changes
  --binary PATH        Worker executable (default: agent_worker.exe next to script)
  --service-name NAME  Windows service name (default: AgentHubWorker)
  --working-dir PATH   Working directory and log root (default: %ProgramData%\AgentHub)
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

$serviceArgumentList = New-Object System.Collections.Generic.List[string]
$serviceArgumentList.Add("service")
$serviceArgumentList.Add((Quote-ProcessArgument $serviceName))
$serviceArgumentList.Add((Quote-ProcessArgument $workingFull))
foreach ($workerArgument in $workerArgs) {
  $serviceArgumentList.Add((Quote-ProcessArgument $workerArgument))
}
$serviceArguments = $serviceArgumentList -join " "
$imagePath = (Quote-ProcessArgument $binaryFull) + " " + $serviceArguments

if ($dryRun) {
  Write-Output "ServiceName: $serviceName"
  Write-Output "BinaryPath: $binaryFull"
  Write-Output "WorkingDirectory: $workingFull"
  Write-Output "LogDirectory: $logDirectory"
  Write-Output "ServiceArguments: $serviceArguments"
  Write-Output "ImagePath: $imagePath"
  exit 0
}

if ($null -ne (Get-Service -Name $serviceName -ErrorAction SilentlyContinue)) {
  Fail "service already exists: $serviceName (remove it with sc.exe delete $serviceName first)"
}

New-Item -ItemType Directory -Path $workingFull -Force | Out-Null
New-Item -ItemType Directory -Path $logDirectory -Force | Out-Null

try {
  New-Service -Name $serviceName -BinaryPathName $imagePath `
    -StartupType Automatic -ErrorAction Stop | Out-Null
} catch {
  Fail "failed to create service ${serviceName}: $($_.Exception.Message)"
}

function Invoke-Sc([string[]]$ScArguments) {
  & sc.exe @ScArguments
  if ($LASTEXITCODE -ne 0) {
    Fail "sc.exe failed with exit code ${LASTEXITCODE}: $($ScArguments -join ' ')"
  }
}

Invoke-Sc @("failure", $serviceName, "reset=", "86400", "actions=",
            "restart/5000/restart/5000/restart/5000")
Invoke-Sc @("failureflag", $serviceName, "1")
Invoke-Sc @("start", $serviceName)
Write-Output "Installed native Windows service ${serviceName} (logs: ${logDirectory})"
