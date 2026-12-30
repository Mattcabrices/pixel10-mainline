# Run on the PC: opens a command line on the phone. Type "exit" to leave.
# Over the USB cable: phone-shell.ps1        Over Wi-Fi: phone-shell.ps1 -Address 192.168.1.23
param([string]$Address)
$env:SSH_OPTS = '-tt'; $old = $env:PHONE_ADDR
if ($Address) { $env:PHONE_ADDR = $Address }
& 'C:\Program Files\Git\bin\bash.exe' "$PSScriptRoot/phone-ssh.sh" 'cd /; exec sh -i'
$env:SSH_OPTS = $null; $env:PHONE_ADDR = $old
