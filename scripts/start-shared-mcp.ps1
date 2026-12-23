#Requires -Version 5.1
[CmdletBinding()]
param(
    [string]$Binary = 'codebase-memory-mcp.exe',
    [ValidateRange(1, 65535)][int]$Port = 9750,
    [string[]]$Workspace = @(),
    [string[]]$ReadOnlyWorkspace = @(),
    [ValidateRange(1, 604800)][int]$SessionSeconds = 1800,
    [ValidateRange(0, 604800)][int]$IdleSeconds = 0
)

$ErrorActionPreference = 'Stop'
$executable = (Get-Command -Name $Binary -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
$arguments = @("--mcp-http=$Port", "--http-session-seconds=$SessionSeconds", "--http-idle-seconds=$IdleSeconds")
foreach ($mode in 'workspace', 'readonly') {
    $bindings = if ($mode -eq 'workspace') { $Workspace } else { $ReadOnlyWorkspace }
    foreach ($binding in $bindings) {
        if ($binding -notmatch '^([A-Za-z_][A-Za-z0-9_]*)=(.+)$') {
            throw 'Expected ENV_NAME=checkout for each HTTP workspace.'
        }
        $key = $Matches[1]
        $root = Get-Item -LiteralPath $Matches[2] -ErrorAction Stop
        if (!$root.PSIsContainer -or $root.PSProvider.Name -ne 'FileSystem' -or
            [string]::IsNullOrEmpty([Environment]::GetEnvironmentVariable($key))) {
            throw "Check the workspace directory and environment variable $key."
        }
        $arguments += '"--http-' + $mode + '=' + $key + '=' + $root.FullName.Replace('\', '/') + '"'
    }
}
if ($arguments.Count -le 3) {
    throw 'Provide at least one workspace.'
}
$command = $arguments -join ' '
$endpoint = "http://127.0.0.1:$Port/mcp"

function Get-CbmHttpOwner {
    $listener = Get-NetTCPConnection -LocalPort $Port -LocalAddress '127.0.0.1' -State Listen -ErrorAction SilentlyContinue
    if (!$listener) {
        return
    }
    $owner = Get-CimInstance Win32_Process -Filter "ProcessId=$($listener.OwningProcess)"
    if (!$owner -or $owner.ExecutablePath -ne $executable -or !$owner.CommandLine -or
        !$owner.CommandLine.TrimEnd().EndsWith(" $command", [StringComparison]::Ordinal)) {
        throw "Port $Port already has a different listener or workspace configuration."
    }
    return $owner.ProcessId
}

if (!(Get-CbmHttpOwner)) {
    $child = Start-Process -FilePath $executable -ArgumentList $command -WindowStyle Hidden -PassThru
    $timer = [Diagnostics.Stopwatch]::StartNew()
    do {
        Start-Sleep -Milliseconds 150
        if (Get-CbmHttpOwner) {
            break
        }
        if ($child.HasExited -or $timer.Elapsed.TotalSeconds -gt 20) {
            throw "MCP did not start at $endpoint. Check the port, workspace grants and bearer environment variables."
        }
    } while ($true)
}
Write-Output $endpoint
