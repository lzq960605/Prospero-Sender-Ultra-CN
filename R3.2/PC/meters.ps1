[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
Set-Location $PSScriptRoot
$info=@(& ./Tom-LinkCheck.ps1)
while($true){
 $rows=foreach($n in [Net.NetworkInformation.NetworkInterface]::GetAllNetworkInterfaces()){
  $a=$info | Where-Object Name -eq $n.Name
  if(!$a){continue}
  $p=$n.GetIPProperties()
  $s=$n.GetIPv4Statistics()
  [pscustomobject]@{name=$n.Name;bus=$a.Bus;up=($n.OperationalStatus -eq 'Up');speed=($n.Speed/1e6);mtu=$p.GetIPv4Properties().Mtu;ip=($p.UnicastAddresses.Address | Where-Object AddressFamily -eq InterNetwork) -join ', ';tx=$s.BytesSent;rx=$s.BytesReceived}
 }
 ConvertTo-Json -InputObject @($rows) -Compress
 Start-Sleep -Seconds 1
}
