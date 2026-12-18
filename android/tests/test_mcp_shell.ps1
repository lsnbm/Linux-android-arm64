param(
    [Parameter(Mandatory = $true)]
    [string]$Endpoint
)

$ErrorActionPreference = 'Stop'
$script:RequestId = 0

function Invoke-McpRequest([string]$Method, [hashtable]$Parameters) {
    $script:RequestId++
    $request = @{
        jsonrpc = '2.0'
        id = $script:RequestId
        method = $Method
        params = $Parameters
    } | ConvertTo-Json -Depth 20 -Compress
    $reply = Invoke-RestMethod -Uri $Endpoint -Method Post -ContentType 'application/json' -Headers @{
        Accept = 'application/json, text/event-stream'
        'MCP-Protocol-Version' = '2025-06-18'
    } -Body $request -TimeoutSec 20 -NoProxy
    if ($reply.id -ne $script:RequestId) { throw 'JSON-RPC response id mismatch' }
    return $reply
}

function Assert-Test([bool]$Condition, [string]$Name) {
    if (-not $Condition) { throw "FAIL: $Name" }
    Write-Host "PASS: $Name"
}

function Invoke-Shell([hashtable]$Arguments) {
    $reply = Invoke-McpRequest 'tools/call' @{ name = 'android_shell_execute'; arguments = $Arguments }
    if ($reply.error) { throw ($reply.error | ConvertTo-Json -Compress) }
    if (-not $reply.result.structuredContent.data) { throw ($reply.result | ConvertTo-Json -Depth 10 -Compress) }
    Assert-Test ($reply.result.isError -eq (-not $reply.result.structuredContent.ok)) 'MCP error flag matches operation result'
    return $reply.result.structuredContent
}

$reply = Invoke-McpRequest 'initialize' @{
    protocolVersion = '2025-06-18'
    capabilities = @{}
    clientInfo = @{ name = 'mcp-shell-regression'; version = '1.0' }
}
Assert-Test ($reply.result.serverInfo.name -eq 'LS_KTool') 'initialize'
$reply = Invoke-McpRequest 'tools/list' @{}
$tool = @($reply.result.tools | Where-Object name -eq 'android_shell_execute')
Assert-Test ($tool.Count -eq 1) 'shell tool discovery'
Assert-Test ($tool[0].inputSchema.properties.timeout_ms.default -eq 30000) 'default timeout schema'
Assert-Test ($tool[0].inputSchema.properties.timeout_ms.maximum -eq 180000) 'maximum timeout schema'

$result = Invoke-Shell @{ command = 'pwd' }
Assert-Test ($result.ok -and $result.data.stdout.Trim().StartsWith('/')) 'default working directory'
$defaultDirectory = $result.data.stdout
Write-Host "DEVICE cwd: $($defaultDirectory.Trim())"
$result = Invoke-Shell @{ command = 'id; uname -s; getprop ro.build.version.release' }
Assert-Test ($result.ok -and $result.data.stdout -match 'uid=' -and $result.data.stdout -match 'Linux') 'id, uname and Android getprop'
Write-Host $result.data.stdout.Trim()
$result = Invoke-Shell @{ command = 'pwd'; cwd = '/' }
Assert-Test ($result.ok -and $result.data.stdout -ceq "/`n") 'explicit working directory'
$result = Invoke-Shell @{ command = 'cd /; export MCP_SHELL_TEST_VALUE=local; printf "%s\n" "$MCP_SHELL_TEST_VALUE"' }
Assert-Test ($result.ok -and $result.data.stdout -ceq "local`n") 'shell builtins and variables'
$result = Invoke-Shell @{ command = 'pwd; printf "%s" "${MCP_SHELL_TEST_VALUE-unset}"' }
Assert-Test ($result.ok -and $result.data.stdout -ceq ($defaultDirectory + 'unset')) 'cwd and environment do not leak across calls'
$result = Invoke-Shell @{ command = 'printf "one\ntwo\n" | wc -l' }
Assert-Test ($result.ok -and $result.data.stdout.Trim() -eq '2') 'pipeline'
$result = Invoke-Shell @{ command = 'printf ignored > /dev/null; printf "redirect-ok\n"' }
Assert-Test ($result.ok -and $result.data.stdout -ceq "redirect-ok`n") 'redirection to /dev/null'
$result = Invoke-Shell @{ command = 'for item in one two; do printf "%s\n" "$item"; done' }
Assert-Test ($result.ok -and $result.data.stdout -ceq "one`ntwo`n") 'multicommand shell script'
$result = Invoke-Shell @{ command = 'printf "out\n"; printf "err\n" >&2; exit 7' }
Assert-Test (-not $result.ok -and $result.data.exit_code -eq 7 -and $result.data.stdout -ceq "out`n" -and $result.data.stderr -ceq "err`n") 'separate stdout/stderr and nonzero exit'
$result = Invoke-Shell @{ command = 'read value; printf "stdin-status=%s\n" "$?"' }
Assert-Test ($result.ok -and $result.data.stdout -ceq "stdin-status=1`n") 'noninteractive stdin EOF'
$result = Invoke-Shell @{ command = 'printf 0123456789abcdefghij'; max_output_bytes = 8 }
Assert-Test ($result.ok -and $result.data.truncated -and $result.data.stdout -ceq '01234567') 'bounded output with truncation'
$result = Invoke-Shell @{ command = 'printf "before-timeout\n"; sleep 2; printf unexpected'; timeout_ms = 200 }
Assert-Test (-not $result.ok -and $result.data.timed_out -and $result.data.exit_code -eq 137 -and $result.data.signal -eq 9 -and $result.data.stdout -ceq "before-timeout`n" -and $result.data.duration_ms -lt 2000) 'timeout preserves partial output and terminates shell'
$result = Invoke-Shell @{ command = 'exec 1>&- 2>&-; sleep 2'; timeout_ms = 200 }
Assert-Test (-not $result.ok -and $result.data.timed_out -and $result.data.duration_ms -lt 2000) 'timeout even with closed output streams'
$result = Invoke-Shell @{ command = 'sleep 2 & printf "background-started\n"' }
Assert-Test ($result.ok -and $result.data.stdout -ceq "background-started`n" -and $result.data.duration_ms -lt 2000) 'background child does not hold request open'
$result = Invoke-Shell @{ command = 'pwd'; cwd = '/proc/self/mcp-shell-nonexistent-directory' }
Assert-Test (-not $result.ok -and $result.data.exit_code -eq 126 -and $result.data.stderr -match 'working directory') 'invalid cwd returns execution error'
$result = Invoke-Shell @{ command = 'printf "maximum-timeout-ok\n"'; timeout_ms = 180000 }
Assert-Test ($result.ok -and $result.data.stdout -ceq "maximum-timeout-ok`n") '180 second timeout accepted'
$reply = Invoke-McpRequest 'tools/call' @{ name = 'android_shell_execute'; arguments = @{ command = 'printf unused'; timeout_ms = 180001 } }
Assert-Test ($reply.error.code -eq -32602) 'timeout above 180 seconds rejected before execution'
$reply = Invoke-McpRequest 'tools/call' @{ name = 'android_shell_execute'; arguments = @{ command = 'printf unused'; timeout_ms = 0 } }
Assert-Test ($reply.error.code -eq -32602) 'invalid timeout rejected before execution'
$reply = Invoke-McpRequest 'tools/call' @{ name = 'android_shell_execute'; arguments = @{ command = '' } }
Assert-Test ($reply.error.code -eq -32602) 'empty command rejected'
$reply = Invoke-McpRequest 'tools/call' @{ name = 'android_shell_execute'; arguments = @{ command = "printf unused`0" } }
Assert-Test ($reply.result.isError -and $reply.result.structuredContent.error -match 'NUL') 'embedded NUL rejected'
$result = Invoke-Shell @{ command = 'printf "after-tests-ok\n"' }
Assert-Test ($result.ok -and $result.data.stdout -ceq "after-tests-ok`n") 'service remains usable after failures'
Write-Host "All MCP shell checks passed: $Endpoint"