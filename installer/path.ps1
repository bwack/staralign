# Adds or removes one folder in the user's PATH.
# Done here because NSIS strings are too short to hold a long PATH safely.
param([ValidateSet('add', 'remove')] [string]$Action, [string]$Dir)
$ErrorActionPreference = 'Stop'

$key = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Environment', $true)
# read it unexpanded, so entries like %USERPROFILE%\bin stay as they are
$old = $key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
$kind = if ($key.GetValueNames() -contains 'Path') { $key.GetValueKind('Path') } else { 'ExpandString' }

$parts = @($old -split ';' | Where-Object { $_ -and $_.TrimEnd('\') -ne $Dir.TrimEnd('\') })
if ($Action -eq 'add') { $parts += $Dir }
$key.SetValue('Path', ($parts -join ';'), $kind)
$key.Close()
