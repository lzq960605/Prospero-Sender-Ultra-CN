param([int]$TomMtu=1500)
$ErrorActionPreference='Stop'
if (-not ('TomUsbBus' -as [type])) {
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;
public static class TomUsbBus {
 [DllImport("kernel32.dll",CharSet=CharSet.Unicode)]
 static extern SafeFileHandle CreateFile(string path,uint access,int share,IntPtr attrs,int mode,int flags,IntPtr template);
 [DllImport("kernel32.dll")]
 static extern bool DeviceIoControl(SafeFileHandle handle,int op,int[] input,int size,[Out]int[] output,int capacity,out int returned,IntPtr asyncPtr);
 public static string Read(string hub,int port) {
  using(var h=CreateFile(hub,0x40000000,3,IntPtr.Zero,3,0,IntPtr.Zero)){
   int n; var result=new int[4];
   if(h.IsInvalid || !DeviceIoControl(h,0x22045c,new int[]{port,16,4,0},16,result,16,out n,IntPtr.Zero) || n<16) return "Unknown";
   return (result[3]&4)!=0?"SuperSpeedPlus":(result[3]&1)!=0?"SuperSpeed":"USB 2 or lower";
  }
 }
}
"@
}
function Get-TomUsbBus([string]$DeviceId) {
 if (!$DeviceId) {return 'Unknown'}
 if ($DeviceId -notlike 'USB\*') {return 'Non-USB'}
 try {
  $parent=(Get-PnpDeviceProperty -InstanceId $DeviceId -KeyName DEVPKEY_Device_Parent).Data
  $port=(Get-PnpDeviceProperty -InstanceId $DeviceId -KeyName DEVPKEY_Device_Address).Data
  if (!$port -or !$parent) {return 'Unknown'}
  $hub='\\?\'+$parent.Replace('\','#')+'#{f18a0e88-c30c-11d0-8815-00a0c906bed8}'
  [TomUsbBus]::Read($hub,$port)
 } catch { 'Unknown' }
}
foreach($nic in Get-NetAdapter -Physical | Where-Object {$_.MediaType -eq '802.3'}) {
 $mtu=(Get-NetIPInterface -InterfaceIndex $nic.ifIndex -AddressFamily IPv4).NlMtu
 $ip=(Get-NetIPAddress -InterfaceIndex $nic.ifIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue).IPAddress
 [pscustomobject]@{Name=$nic.Name;State=$nic.Status;IPv4=$ip -join ',';Ethernet=$nic.LinkSpeed;Bus=Get-TomUsbBus $nic.PnPDeviceID;IPv4MTU=$mtu;TomUSBExpected=$TomMtu;Comparison=if($nic.Status -ne 'Up'){'Offline'}elseif(!$mtu){'Unknown'}elseif($mtu -eq $TomMtu){'Match'}else{'Mismatch'}}
}
