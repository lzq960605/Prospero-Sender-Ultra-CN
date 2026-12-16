// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra: Configure dongles (upgraded 0.46 per-dongle tuning).
// Tailors Windows NIC settings for each PS5 USB Ethernet lane (RTL8156/8157/8159, AX88179, CDC-NCM):
//   - Jumbo Packet matched to the PS5 lane's MTU (9014 for 5G/10G, 4088 for 2.5G, 1514 for 1G/USB 2.0,
//     capped at 9014 when "Dongles on a network switch" is ticked)
//   - Per-adapter LSO off + RSC off (keeps PC-wide TaskOffload intact so other NICs like 10 GbE LAN
//     keep hardware offloads; only touches PC-wide TaskOffload if split frames are actively detected)
//   - TX/RX Buffers raised to max on >= 2.5 GbE dongles
//   - Flow Control: Rx & Tx Enabled on a network switch (prevents 10G->5G SFP+ buffer overflow),
//     Disabled when direct-cabled to the PS5
//   - EEE, Green Ethernet, Power Saving, Idle Power, and USB Selective Suspend off
//   - Duplicate MAC fix where a port shares one with the PS5's dongle or another PC port
//   - Static 10.0.x.1/24 fix when a direct-cabled dongle is stuck on 169.254.x.x (stops Windows' 5-min APIPA drop)
//   - Adapter restarted to apply cleanly
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;

namespace PSUltra
{
    class DonglePort
    {
        public string Ip, Name, Lane;
        public string Mac = "", Why = "";
        public string StaticIp = "";        // 0.46: non-empty when stuck on 169.254.x.x (direct-cabled) -> assign 10.0.x.1/24
        public int Frame, Jumbo, WasMtu;
        public int LaneFrame;               // the lane's frame size on the PS5 when Frame was cut to SwitchMaxFrame (0: not cut)
        public int MaxJumbo;                // the most Jumbo Packet may be (0: no limit)
        public int Mbit;                    // PC-side link speed in Mbit/s
        public bool MaxBuffers;             // raise *ReceiveBuffers / *TransmitBuffers to max (>= 2.5 GbE)
        public bool OnSwitch;               // Flow Control: true -> Rx & Tx Enabled (3), false -> Disabled (0)
    }

    class DonglePlan
    {
        public List<DonglePort> Ports = new List<DonglePort>();
        public List<string> Problems = new List<string>();
        public bool DisableGlobalOffload;   // 0.46: only true when PS5 actively reports split frames on a jumbo lane
    }

    static class Dongles
    {
        public const int SplitFrames = 3000;     // frames averaging less on a jumbo lane: the PC is sending small ones
        public const int SwitchMaxFrame = 9000;  // switches take 9000-byte frames (9014 in Windows)

        [DllImport("iphlpapi.dll", ExactSpelling = true)]
        static extern int SendARP(uint destIp, uint srcIp, byte[] mac, ref uint length);

        static uint Ip(string address)
        {
            byte[] b = IPAddress.Parse(address).GetAddressBytes();
            return (uint)(b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24);
        }

        /// <summary>The MAC the PS5's adapter answers ARP with ("" when it doesn't).</summary>
        static string Ps5Mac(string remote, string local)
        {
            try
            {
                byte[] mac = new byte[8];
                uint length = 8;
                if (SendARP(Ip(remote), Ip(local), mac, ref length) != 0) return "";
                List<string> hex = new List<string>();
                for (int i = 0; i < length && i < 8; i++) hex.Add(mac[i].ToString("x2"));
                return string.Join(":", hex.ToArray());
            }
            catch (Exception)
            {
                return "";
            }
        }

        static string NewMac()
        {
            byte[] b = new byte[5];
            new Random().NextBytes(b);
            StringBuilder s = new StringBuilder("02");      // locally administered
            foreach (byte x in b) s.Append(x.ToString("X2"));
            return s.ToString();
        }

        /// <summary>Windows' PC-wide task offload switch: 1 on, 0 off, -1 unknown.</summary>
        static int TaskOffload()
        {
            try
            {
                ProcessStartInfo info = new ProcessStartInfo("powershell.exe", "-NoProfile -Command \"(Get-NetOffloadGlobalSetting).TaskOffload\"");
                info.UseShellExecute = false;
                info.RedirectStandardOutput = true;
                info.CreateNoWindow = true;
                using (Process p = Process.Start(info))
                {
                    string text = p.StandardOutput.ReadToEnd().Trim();
                    p.WaitForExit(15000);
                    return text == "Enabled" ? 1 : text == "Disabled" ? 0 : -1;
                }
            }
            catch (Exception)
            {
                return -1;
            }
        }

        static string Prefix3(string ip)
        {
            int last = ip.LastIndexOf('.');
            return last > 0 ? ip.Substring(0, last + 1) : "";
        }

        static string PcIpFor(string ps5Ip)
        {
            string pfx = Prefix3(ps5Ip);
            return pfx.Length > 0 ? pfx + "1" : "";
        }

        /// <summary>Identify which PS5 USB Ethernet lane (RTL/AX/NCM, slot 1..4) this PC adapter belongs to.</summary>
        static bool MatchAdapter(Adapter a, out string family, out int copy, out string remote, out bool linkLocal, out string farMac)
        {
            family = ""; copy = 0; remote = ""; linkLocal = false; farMac = "";

            for (int i = 0; i < Links.RtlLanes.Length; i++)
                if (a.Address.StartsWith(Prefix3(Links.RtlLanes[i])))
                { family = "RTL"; copy = i + 1; remote = Links.RtlLanes[i]; return true; }

            for (int i = 0; i < Links.AxLanes.Length; i++)
                if (a.Address.StartsWith(Prefix3(Links.AxLanes[i])))
                { family = "AX"; copy = i + 1; remote = Links.AxLanes[i]; return true; }

            for (int i = 0; i < Links.NcmLanes.Length; i++)
                if (a.Address.StartsWith(Prefix3(Links.NcmLanes[i])))
                { family = "NCM"; copy = i + 1; remote = Links.NcmLanes[i]; return true; }

            if (!a.Address.StartsWith("169.254.")) return false;
            linkLocal = true;

            // Probe actual PS5 link-local addresses via ARP so we match the exact slot (#1..#4)
            for (int i = 0; i < Links.RtlLinkLocals.Length; i++)
            {
                string mac = Ps5Mac(Links.RtlLinkLocals[i], a.Address);
                if (mac.Length > 0) { family = "RTL"; copy = i + 1; remote = Links.RtlLinkLocals[i]; farMac = mac; return true; }
            }
            for (int i = 0; i < Links.AxLinkLocals.Length; i++)
            {
                string mac = Ps5Mac(Links.AxLinkLocals[i], a.Address);
                if (mac.Length > 0) { family = "AX"; copy = i + 1; remote = Links.AxLinkLocals[i]; farMac = mac; return true; }
            }
            for (int i = 0; i < Links.NcmLinkLocals.Length; i++)
            {
                string mac = Ps5Mac(Links.NcmLinkLocals[i], a.Address);
                if (mac.Length > 0) { family = "NCM"; copy = i + 1; remote = Links.NcmLinkLocals[i]; farMac = mac; return true; }
            }

            // Fallback: a >= 2.5 GbE APIPA adapter is almost certainly a Realtek dongle waiting for DHCP
            if (a.Mbit >= Links.RtlMinMbit)
            {
                family = "RTL"; copy = 1; remote = Links.RtlLinkLocals[0];
                return true;
            }
            return false;
        }

        /// <summary>The PC's ports on the PS5 USB Ethernet lanes and tailored settings for each.</summary>
        public static DonglePlan Plan(string status, bool onSwitch)
        {
            DonglePlan plan = new DonglePlan();
            List<Adapter> every = Links.Adapters();
            Dictionary<string, string[]> lanes = Links.LaneParts(status);
            Dictionary<string, List<string>> macs = new Dictionary<string, List<string>>();
            foreach (Adapter a in every)
            {
                if (a.Mac.Length == 0 || a.Mac == "00:00:00:00:00:00") continue;
                if (!macs.ContainsKey(a.Mac)) macs[a.Mac] = new List<string>();
                macs[a.Mac].Add(a.Address);
            }

            bool anySplitFrames = false;
            foreach (Adapter a in every)
            {
                string family, remote, farMac;
                int copy;
                bool linkLocal;
                if (!MatchAdapter(a, out family, out copy, out remote, out linkLocal, out farMac)) continue;

                string[] part = null;
                lanes.TryGetValue(family + "#" + copy, out part);
                string chip = part != null ? part[0]
                    : family == "RTL" && copy - 1 < Links.RtlHomeChips.Length ? Links.RtlHomeChips[copy - 1]
                    : family == "AX" ? "AX88179" : "CDC-NCM";
                int frame = part != null ? Links.StateNumber(part[1], @"MTU (\d+)") : 0;
                int average = part != null ? Links.StateNumber(part[1], @"frames average (\d+) bytes") : 0;
                bool usb2 = part != null && part[1].IndexOf("USB 2", StringComparison.OrdinalIgnoreCase) >= 0;

                // Tailored default MTU by dongle family & speed when PS5 status hasn't reported one yet
                if (frame == 0)
                {
                    if (family != "RTL" || usb2 || a.Mbit < Links.RtlMinMbit) frame = 1500;
                    else if (a.Mbit <= 2500 || chip.IndexOf("8156", StringComparison.OrdinalIgnoreCase) >= 0) frame = 4000;
                    else frame = 9000;
                }

                DonglePort port = new DonglePort();
                port.Ip = a.Address;
                port.Name = string.IsNullOrEmpty(a.Name) ? a.Address : a.Name;
                port.Lane = chip + (copy > 1 ? " #" + copy : "");
                port.Mbit = a.Mbit;
                port.MaxBuffers = family == "RTL" && a.Mbit >= Links.RtlMinMbit;
                port.OnSwitch = onSwitch;

                if (onSwitch)
                {
                    if (frame > SwitchMaxFrame)
                    {
                        port.LaneFrame = frame;
                        frame = SwitchMaxFrame;
                    }
                    port.MaxJumbo = SwitchMaxFrame + 14;
                }
                port.Frame = frame;
                port.Jumbo = frame > 1500 ? frame + 14 : 1514;     // Windows counts the 14-byte Ethernet header
                port.WasMtu = a.Mtu;

                if (linkLocal && !onSwitch)
                {
                    string ps5Static = family == "RTL" ? Links.RtlLanes[copy - 1]
                        : family == "AX" ? Links.AxLanes[copy - 1]
                        : Links.NcmLanes[copy - 1];
                    port.StaticIp = PcIpFor(ps5Static);
                    plan.Problems.Add(port.Name + ": on Windows APIPA (" + a.Address + "), which drops sockets every 5 minutes — will set static " + port.StaticIp + "/24");
                }
                if (a.Mtu > 0 && frame > 1500 && a.Mtu < frame)
                    plan.Problems.Add(port.Name + ": Jumbo is " + (a.Mtu > 1500 ? a.Mtu + 14 : 1514) + " bytes, the " + port.Lane + " lane's frame size is " + frame);
                if (a.Mtu > 1500 && frame == 1500)
                    plan.Problems.Add(port.Name + ": Jumbo is on (MTU " + a.Mtu + "), but " + port.Lane + " uses 1500-byte frames");
                if (onSwitch && a.Mtu > SwitchMaxFrame)
                    plan.Problems.Add(port.Name + ": Jumbo is " + (a.Mtu + 14) + " bytes, more than a network switch takes (" + (SwitchMaxFrame + 14) + ")");
                if (average > 0 && frame > 1500 && average < SplitFrames)
                {
                    anySplitFrames = true;
                    plan.Problems.Add(port.Lane + ": the PS5 is getting ~" + average + "-byte frames from the PC, not " + frame);
                }

                List<string> twins = new List<string>();
                if (a.Mac.Length > 0 && macs.ContainsKey(a.Mac))
                    foreach (string other in macs[a.Mac])
                        if (other != a.Address) twins.Add(other);
                string far = farMac.Length > 0 ? farMac : (a.Mac.Length > 0 ? Ps5Mac(remote, a.Address) : "");
                if (far.Length > 0 && far == a.Mac)
                {
                    port.Mac = NewMac();
                    port.Why = "the PS5's dongle";
                }
                else if (twins.Count > 0)
                {
                    port.Mac = NewMac();
                    port.Why = "the PC's port on " + twins[0];
                }
                if (port.Mac.Length > 0)
                    plan.Problems.Add(port.Name + ": its MAC address (" + a.Mac + ") is the same as " + port.Why + "'s");
                plan.Ports.Add(port);
            }

            // Only touch PC-wide TaskOffload when split frames are actively observed on a jumbo lane;
            // otherwise leave it alone so other NICs (e.g. 10 GbE LAN) keep full hardware offloads.
            if (anySplitFrames && TaskOffload() == 1)
            {
                plan.DisableGlobalOffload = true;
                plan.Problems.Insert(0, "Windows' PC-wide task offload (LSO) is on while the Realtek driver is splitting jumbo frames");
            }
            return plan;
        }

        public static string ReportPath
        {
            get { return Path.Combine(Path.GetTempPath(), "psl-configure-dongles.txt"); }
        }

        /// <summary>Runs the changes as administrator (one Windows prompt). True when it started;
        /// the report then appears at ReportPath.</summary>
        public static bool Run(DonglePlan plan)
        {
            List<string> rows = new List<string>();
            foreach (DonglePort port in plan.Ports)
            {
                IPAddress.Parse(port.Ip);                                         // only an address goes into the script
                string staticIp = "";
                if (!string.IsNullOrEmpty(port.StaticIp)) { IPAddress.Parse(port.StaticIp); staticIp = port.StaticIp; }
                string mac = Regex.IsMatch(port.Mac ?? "", "^[0-9A-F]{12}$") ? port.Mac : "";
                string why = Regex.Replace(port.Why ?? "", "[^A-Za-z0-9 .-]", "");
                rows.Add("@{ip='" + port.Ip + "'; staticIp='" + staticIp + "'; jumbo=" + port.Jumbo + "; max=" + port.MaxJumbo +
                         "; maxBuf=" + (port.MaxBuffers ? "$true" : "$false") +
                         "; flow=" + (port.OnSwitch ? "3" : "0") +
                         "; mac='" + mac + "'; why='" + why + "'}");
            }
            string script = Script
                .Replace("__GLOBAL_OFFLOAD__", plan.DisableGlobalOffload ? "$true" : "$false")
                .Replace("__PORTS__", string.Join(", ", rows.ToArray()))
                .Replace("__REPORT__", ReportPath.Replace("'", "''"));
            string path = Path.Combine(Path.GetTempPath(), "psl-configure-dongles.ps1");
            try { File.Delete(ReportPath); } catch (Exception) { }
            File.WriteAllText(path, script, new UTF8Encoding(true));
            try
            {
                ProcessStartInfo info = new ProcessStartInfo("powershell.exe", "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + path + "\"");
                info.UseShellExecute = true;
                info.Verb = "runas";
                info.WindowStyle = ProcessWindowStyle.Hidden;
                Process.Start(info);
                return true;
            }
            catch (Exception)
            {
                return false;                                                     // the permission prompt was declined
            }
        }

        const string Script = @"
$ErrorActionPreference = 'Continue'
$r = New-Object System.Collections.Generic.List[string]
if (__GLOBAL_OFFLOAD__) {
    try {
        $was = (Get-NetOffloadGlobalSetting).TaskOffload
        Set-NetOffloadGlobalSetting -TaskOffload Disabled -ErrorAction Stop
        $r.Add(""PC-wide task offload (LSO): was $was, now Disabled (split frames detected)"")
    } catch { $r.Add(""PC-wide task offload: FAILED: $($_.Exception.Message)"") }
}
foreach ($p in @(__PORTS__)) {
    $a = (Get-NetIPAddress -IPAddress $p.ip -ErrorAction SilentlyContinue | Select-Object -First 1).InterfaceAlias
    if (-not $a) { $r.Add(""$($p.ip): no port has this address now""); continue }
    $props = @(Get-NetAdapterAdvancedProperty -Name $a -ErrorAction SilentlyContinue)

    # 1. Jumbo Packet matched to this lane's MTU
    $j = $props | Where-Object { $_.RegistryKeyword -eq '*JumboPacket' } | Select-Object -First 1
    if ($j) {
        $vals = @($j.ValidRegistryValues | Where-Object { $_ -match '^\d+$' } | ForEach-Object { [int]$_ } | Sort-Object)
        $want = $p.jumbo
        if ($p.max -gt 0) { $vals = @($vals | Where-Object { $_ -le $p.max }) }
        if ($vals.Count) {
            if ($want -le 1514) { $want = $vals[0] }
            else {
                $want = $vals | Where-Object { $_ -ge $p.jumbo } | Select-Object -First 1
                if (-not $want) { $want = $vals[-1] }
            }
        }
        try {
            Set-NetAdapterAdvancedProperty -Name $a -RegistryKeyword '*JumboPacket' -RegistryValue $want -NoRestart -ErrorAction Stop
            $r.Add(""${a}: Jumbo Packet $want (was $($j.RegistryValue))"")
        } catch { $r.Add(""${a}: Jumbo Packet FAILED: $($_.Exception.Message)"") }
    } else { $r.Add(""${a}: has no Jumbo Packet setting"") }

    # 2. Power saving, EEE, Green Ethernet, and USB Selective Suspend off
    foreach ($q in $props | Where-Object { $_.DisplayName -match 'EEE|Energy.Efficient|Green|Power Sav|Idle Power|Selective Suspend|U1U2' }) {
        $off = @($q.ValidDisplayValues) | Where-Object { $_ -match '^(Disabled|Disable|Off)$' } | Select-Object -First 1
        if ($off -and $q.DisplayValue -ne $off) {
            try {
                Set-NetAdapterAdvancedProperty -Name $a -DisplayName $q.DisplayName -DisplayValue $off -NoRestart -ErrorAction Stop
                $r.Add(""${a}: $($q.DisplayName) off"")
            } catch { $r.Add(""${a}: $($q.DisplayName) FAILED: $($_.Exception.Message)"") }
        }
    }

    # 3. Per-adapter LSO and RSC off (leaves other NICs untouched)
    Disable-NetAdapterLso -Name $a -IPv4 -IPv6 -NoRestart -ErrorAction SilentlyContinue
    Disable-NetAdapterRsc -Name $a -IPv4 -IPv6 -NoRestart -ErrorAction SilentlyContinue
    foreach ($kw in @('*LsoV1IPv4', '*LsoV2IPv4', '*LsoV2IPv6')) {
        $lp = $props | Where-Object { $_.RegistryKeyword -eq $kw } | Select-Object -First 1
        if ($lp -and $lp.RegistryValue -ne '0') {
            Set-NetAdapterAdvancedProperty -Name $a -RegistryKeyword $kw -RegistryValue '0' -NoRestart -ErrorAction SilentlyContinue
        }
    }
    $r.Add(""${a}: LSO & RSC off"")

    # 4. TX/RX Buffers -> max on >= 2.5 GbE Realtek dongles
    if ($p.maxBuf) {
        foreach ($kw in @('*ReceiveBuffers', '*TransmitBuffers')) {
            $bp = $props | Where-Object { $_.RegistryKeyword -eq $kw } | Select-Object -First 1
            if ($bp) {
                $bvals = @($bp.ValidRegistryValues | Where-Object { $_ -match '^\d+$' } | ForEach-Object { [int]$_ } | Sort-Object)
                $bmax = if ($bvals.Count) { $bvals[-1] } elseif ($bp.NumericParameterMaxValue) { [int]$bp.NumericParameterMaxValue } else { 0 }
                if ($bmax -gt 0 -and [int]$bp.RegistryValue -ne $bmax) {
                    try {
                        Set-NetAdapterAdvancedProperty -Name $a -RegistryKeyword $kw -RegistryValue $bmax -NoRestart -ErrorAction Stop
                        $r.Add(""${a}: $($bp.DisplayName) $bmax (was $($bp.RegistryValue))"")
                    } catch { }
                }
            }
        }
    }

    # 5. Flow Control: Rx & Tx Enabled (3) on a switch, Disabled (0) when direct-cabled to PS5
    $fc = $props | Where-Object { $_.RegistryKeyword -eq '*FlowControl' } | Select-Object -First 1
    if ($fc -and $fc.RegistryValue -ne [string]$p.flow) {
        try {
            Set-NetAdapterAdvancedProperty -Name $a -RegistryKeyword '*FlowControl' -RegistryValue ([string]$p.flow) -NoRestart -ErrorAction Stop
            $fcLabel = if ($p.flow -eq 3) { 'Rx & Tx Enabled (switch)' } else { 'Disabled (direct)' }
            $r.Add(""${a}: Flow Control $fcLabel"")
        } catch { }
    }

    # 6. Duplicate MAC fix
    if ($p.mac) {
        try {
            Set-NetAdapterAdvancedProperty -Name $a -RegistryKeyword 'NetworkAddress' -RegistryValue $p.mac -NoRestart -ErrorAction Stop
            $r.Add(""${a}: new MAC address $($p.mac) (it shared one with $($p.why))"")
        } catch { $r.Add(""${a}: new MAC address FAILED: $($_.Exception.Message)"") }
    }

    # 7. Static 10.0.x.1/24 when stuck on 169.254.x.x (direct-cabled) to eliminate 5-minute APIPA drops
    if ($p.staticIp) {
        try {
            Get-NetIPAddress -InterfaceAlias $a -AddressFamily IPv4 -ErrorAction SilentlyContinue | Remove-NetIPAddress -Confirm:$false -ErrorAction SilentlyContinue
            New-NetIPAddress -InterfaceAlias $a -IPAddress $p.staticIp -PrefixLength 24 -ErrorAction Stop | Out-Null
            $r.Add(""${a}: static IP $($p.staticIp)/24 (replaced APIPA $($p.ip))"")
        } catch { $r.Add(""${a}: static IP FAILED: $($_.Exception.Message)"") }
    }

    try { Restart-NetAdapter -Name $a -Confirm:$false -ErrorAction Stop; $r.Add(""${a}: restarted"") }
    catch { $r.Add(""${a}: restart FAILED: $($_.Exception.Message)"") }
}
$r | Out-File -Encoding utf8 -FilePath '__REPORT__'
";
    }
}
