# Signs the Windows programs before they are zipped. Holds no secrets: the certificate stays in the Windows
# certificate store, on a token, or with the signing service that put it there.
#   powershell -ExecutionPolicy Bypass -File tools\sign-windows.ps1 -Thumbprint HEX -Folder build\bin
# Run it on the final files, once: signing changes them, so make the zip and the checksums afterwards.
param(
  [Parameter(Mandatory)][string]$Thumbprint,
  [string]$Folder = "build\bin",
  [string]$TimestampServer = "http://timestamp.digicert.com", # keeps signatures valid after the certificate expires
  [switch]$NoTimestamp # tests only
)
$ErrorActionPreference = "Stop"
$cert = Get-ChildItem Cert:\CurrentUser\My, Cert:\LocalMachine\My -CodeSigningCert | Where-Object Thumbprint -eq $Thumbprint | Select-Object -First 1
if (!$cert) { throw "No code signing certificate with that thumbprint" }
foreach ($name in "bloodvnc.exe", "bloodvnc-window.exe") {
  $file = Join-Path $Folder $name
  $how = @{ FilePath = $file; Certificate = $cert; HashAlgorithm = "SHA256" }
  if (!$NoTimestamp) { $how.TimestampServer = $TimestampServer }
  Set-AuthenticodeSignature @how | Out-Null
  $s = Get-AuthenticodeSignature $file
  if ($s.SignerCertificate.Thumbprint -ne $Thumbprint) { throw "$name was not signed: $($s.StatusMessage)" }
  if ($s.Status -eq "HashMismatch") { throw "$name is damaged" }
  if (!$NoTimestamp -and !$s.TimeStamperCertificate) { throw "$name has no timestamp" }
  "$name $($s.Status), timestamp: $([bool]$s.TimeStamperCertificate)"
}
