param(
    [string]$PublicKeyPath = (Join-Path $HOME '.ssh\id_ed25519.pub')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (Test-Path variable:PSNativeCommandUseErrorActionPreference) {
    $PSNativeCommandUseErrorActionPreference = $false
}

$ssh = (Get-Command ssh -ErrorAction Stop).Source
$fields = (Get-Content -LiteralPath $PublicKeyPath -Raw).Trim() -split '\s+'
if ($fields.Count -lt 2 -or $fields[0] -ne 'ssh-ed25519' -or $fields[1] -notmatch '^[A-Za-z0-9+/]+={0,2}$') {
    throw 'Expected an OpenSSH Ed25519 public key, not a private key.'
}

& $ssh -o BatchMode=yes -o ConnectTimeout=10 ls-relay 'true'
if ($LASTEXITCODE -eq 0) {
    Write-Host 'SSH public-key login is already working: ssh ls-relay'
    exit 0
}

$publicKey = $fields[0] + ' ' + $fields[1]
$remote = "set -eu; umask 077; mkdir -p /root/.ssh; chmod 700 /root/.ssh; touch /root/.ssh/authorized_keys; if ! grep -qxF '$publicKey' /root/.ssh/authorized_keys; then printf '\n%s\n' '$publicKey' >> /root/.ssh/authorized_keys; fi; chmod 600 /root/.ssh/authorized_keys; printf 'PUBLIC_KEY_INSTALLED\n'"

Write-Host 'Enter the server password directly at the SSH prompt. It is not saved.'
& $ssh -o PreferredAuthentications=password,keyboard-interactive -o PasswordAuthentication=yes -o PubkeyAuthentication=no -o NumberOfPasswordPrompts=1 ls-relay $remote
if ($LASTEXITCODE -ne 0) {
    throw 'Public-key registration did not complete.'
}

& $ssh -o BatchMode=yes -o ConnectTimeout=10 ls-relay 'printf "SSH_KEY_LOGIN_OK\n"; id -un'
if ($LASTEXITCODE -ne 0) {
    throw 'Registration returned success, but public-key login is not working yet.'
}
Write-Host 'SSH public-key login is ready: ssh ls-relay'