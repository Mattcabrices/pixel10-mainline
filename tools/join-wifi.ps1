# Run on the PC: asks on the phone for a Wi-Fi name and password. Nothing is saved on the PC.
$env:SSH_OPTS = '-tt'
& 'C:\Program Files\Git\bin\bash.exe' "$PSScriptRoot/phone-ssh.sh" 'sh /usr/local/bin/wifi-join'
$env:SSH_OPTS = $null
