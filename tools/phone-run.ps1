# Runs one shell command on the phone's Linux serial console and prints its output. Usage: phone-run.ps1 -Cmd "..." [-Seconds 20]
param([Parameter(Mandatory)][string]$Cmd,[int]$Seconds=20)
$c=Get-PnpDevice -PresentOnly -Class Ports | Where-Object { $_.InstanceId -match 'VID_1D6B&PID_0104' } | Select-Object -First 1
if(-not $c){ 'no Linux console'; exit 4 }; $null=$c.FriendlyName -match '\((COM\d+)\)'
$p=New-Object IO.Ports.SerialPort $Matches[1],115200; $p.DtrEnable=$true; $p.ReadBufferSize=4194304; $p.Encoding=[Text.Encoding]::UTF8; $p.Open()
try { $p.Write("stty -echo`n"); Start-Sleep -Milliseconds 400; $null=$p.ReadExisting()
  $p.Write("echo S_T_A''RT; { $Cmd ; } 2>&1; echo; echo E_N''D`n"); $b=New-Object Text.StringBuilder; $t=(Get-Date).AddSeconds($Seconds)
  while((Get-Date) -lt $t){ $null=$b.Append($p.ReadExisting()); if($b.ToString().Contains('E_ND')){break}; Start-Sleep -Milliseconds 50 } } finally { $p.Close() }
$s=$b.ToString() -replace "`r",'' -replace '\x1b\[[0-9;]*[A-Za-z]',''; $i=$s.IndexOf('S_T_ART'); if($i -ge 0){$s=$s.Substring($i+8)}; $k=$s.IndexOf('E_ND'); if($k -ge 0){$s.Substring(0,$k).TrimEnd()}else{$s; 'TIMED OUT'; exit 5}
