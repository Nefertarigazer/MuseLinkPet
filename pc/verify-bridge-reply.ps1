param([string]$Path,[string]$ReqId,[string]$Agent,[int]$Seq)
$ErrorActionPreference='Stop'
. "$PSScriptRoot\muselink-common.ps1"
. "$PSScriptRoot\muselink-identity.ps1"
$identity=Get-MLIdentity $Agent
if (!$identity){exit 2}
$r=Test-MLSignedReply $identity (Read-MLUtf8 $Path) $ReqId $Seq
if (!$r.ok){exit 3}
$r.inner | Select-Object req_id,seq,status,final | ConvertTo-Json -Compress
