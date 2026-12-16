// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra: which links reach the PS5 (ported from pw_bonded.py's
// auto_routes, link_name, lane_parts and separate_lanes).
using System;
using System.Collections.Generic;
using System.Net;
using System.Net.NetworkInformation;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32;

namespace PSUltra
{
    /// <summary>What a link has carried. Kept by the PS5's address on it, so it outlives a re-detect.</summary>
    class LinkStat
    {
        public long Bytes;          // file bytes landed on the PS5 over this link
        public long Sent;           // 0.25: file bytes handed to this link (the PS5 may still hold them in memory)
        public long Wire;           // bytes put on the wire (smaller with LZ4)
        public int Connections;     // connections open right now
        public long Pieces;         // pieces answered
        public long SendTicks;      // Stopwatch ticks spent putting pieces on the wire (on the cable: waiting for it too)
        public long AnswerTicks;    // ... and waiting for the PS5's answer to each, which is its write
    }

    /// <summary>One link to the receiver: the PS5's address on it and the PC's.</summary>
    class Route
    {
        public string Remote;       // the PS5's address on this link
        public string Local;        // the PC's address on it (connections bind to it)
        public int Port = Proto.Port;
        public int Threads = 4;     // connections it gets
        public bool Lane;           // a USB adapter the receiver drives itself (not the PS5's own networking)
        public bool Wifi;           // the home network (Wi-Fi, or Ethernet through a router)
        public bool SeparateWiredPath; public bool WiredHome { get { return Wifi && LocalWired && LocalMbps >= 1000 && SeparateWiredPath; } }
        public bool CanShareLarge(bool huge) { return Fast || (huge && WiredHome); }
        public bool Fast;           // gets the large files: a Realtek lane or the USB bridge cable
        public int BigSlots = 1;    // large files it sends at once
        public int PieceBytes = Proto.ChunkSize;   // a large file's piece on this link
        public int Ahead = 1;       // pieces a connection keeps on their way at once (0.12: 2 on the fast links)
        public bool OnNetwork;      // 0.30: a Realtek adapter on a switch or router, at the address the network gave it
        public bool OnUsb2;         // an adapter on one of the PS5's USB 2.0 ports: 480 Mbit/s whatever its Ethernet says
        public bool Usb;            // the USB bridge cable (Remote is "usb", "usb2" or "usb3")
        public int UsbIndex;        // which cable: 0 the first
        public string Name = "";    // RTL8157, AX88179, PS5 Ethernet, Home network
        public string Kind = "";    // 5 GbE, 2.5 GbE, 1 GbE, Ethernet, Wi-Fi / LAN
        public string State = "";   // what the receiver says about its adapter
        public int Mbit;            // the link's line rate, 0 when not known
        public int Mtu;             // a Realtek lane's frame size on the PS5, 0 when the receiver doesn't say
        public int LocalMbps; public bool LocalWired; public string LocalModel = ""; public int LocalMtu;        // the PC adapter's MTU on this link, 0 when not known
        public string LocalUsb = ""; // the PC adapter's USB bus speed ("USB 3.2", "USB 3.0", "USB 2.0"), "" if non-USB
        public bool LocalUsb2;      // true when the PC USB adapter is capped at USB 2.0 (480 Mbit/s)
        public int FrameAvg;        // the average frame the PS5 got on it, bytes (0: not said)
        public double EstimateMb;   // what Turbo measured this kind of link at, MB/s
        public bool Enabled = true; // "Use this device"
        public bool Up;             // answered the last check
        public LinkStat Stat = new LinkStat();
    }

    class Adapter
    {
        public string Address;
        public int Mbit;
        public bool Wired;
        public int Mtu;
        public string Name;
        public string Mac = "";     // "aa:bb:cc:dd:ee:ff", "" when not known
        public string UsbSpeed = ""; // "USB 3.2", "USB 3.0", "USB 2.0", "" for non-USB
        public bool Usb2;
    }

    static class Links
    {
        public const string DirectPs5 = "10.0.0.2";               // the PS5's own Ethernet port (receiver's address)
        public const string DirectLinkLocal = "169.254.77.4";
        public const string AxLinkLocal = "169.254.77.2";
        public const string RtlLinkLocal = "169.254.77.3";
        /// <summary>0.22: above 0 when the PS5 runs Prospero Receiver App (game memory): the pieces a fast
        /// link keeps on their way per connection; the slower links keep half.</summary>
        public static int AppAhead;
        public static readonly string[] RtlLanes = { "10.0.2.2", "10.0.3.2", "10.0.4.2", "10.0.11.2" };
        public static readonly string[] RtlLinkLocals = { "169.254.77.3", "169.254.78.3", "169.254.79.3", "169.254.83.3" };
        public static readonly string[] AxLanes = { "10.0.1.2", "10.0.5.2", "10.0.6.2", "10.0.10.2" };
        public static readonly string[] AxLinkLocals = { "169.254.77.2", "169.254.78.2", "169.254.79.2", "169.254.83.2" };
        public static readonly string[] RtlHomeChips = { "RTL8156", "RTL8157", "RTL8159", "RTL" };
        // 0.46: universal CDC-NCM / CDC-ECM USB Ethernet lanes (receiver 0.56+). Standard
        // 1500-byte MTU: no jumbo needed. Each has a fixed address and a link-local fallback; the
        // lane number is the third octet (7 -> #1, 8 -> #2, 9 -> #3, 12 -> #4).
        public static readonly string[] NcmLanes = { "10.0.7.2", "10.0.8.2", "10.0.9.2", "10.0.12.2" };
        public static readonly string[] NcmLinkLocals = { "169.254.80.2", "169.254.81.2", "169.254.82.2", "169.254.84.2" };
        public const int RtlMinMbit = 2500;                        // a PC port linked this fast is a Realtek lane's

        [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
        static extern int CM_Locate_DevNodeW(out uint devInst, string deviceId, int flags);
        [DllImport("cfgmgr32.dll")]
        static extern int CM_Get_Parent(out uint parentInst, uint devInst, int flags);
        [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
        static extern int CM_Get_Device_IDW(uint devInst, StringBuilder buf, int bufLen, int flags);
        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern IntPtr CreateFileW(string name, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(IntPtr h, uint code, byte[] inb, int inl, byte[] outb, int outl, out int ret, IntPtr ov);
        [DllImport("kernel32.dll")]
        static extern bool CloseHandle(IntPtr h);

        /// <summary>Queries Windows for a USB network adapter's actual negotiated USB bus speed
        /// ("USB 3.2", "USB 3.0", or "USB 2.0") via IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2.</summary>
        public static string QueryUsbSpeed(string netId, out bool isUsb2)
        {
            isUsb2 = false;
            if (string.IsNullOrEmpty(netId)) return "";
            try
            {
                string pnpId = null;
                using (RegistryKey k = Registry.LocalMachine.OpenSubKey(
                    @"SYSTEM\CurrentControlSet\Control\Network\{4D36E972-E325-11CE-BFC1-08002BE10318}\" + netId + @"\Connection"))
                {
                    if (k != null) pnpId = k.GetValue("PnpInstanceID") as string;
                }
                if (string.IsNullOrEmpty(pnpId) || !pnpId.StartsWith("USB\\", StringComparison.OrdinalIgnoreCase)) return "";
                string loc = null;
                using (RegistryKey k = Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\" + pnpId))
                {
                    if (k != null) loc = k.GetValue("LocationInformation") as string;
                }
                if (string.IsNullOrEmpty(loc)) return "";
                Match pm = Regex.Match(loc, @"Port_#(\d+)");
                int port;
                if (!pm.Success || !int.TryParse(pm.Groups[1].Value, out port) || port <= 0) return "";
                uint dev, parent;
                if (CM_Locate_DevNodeW(out dev, pnpId, 0) != 0) return "";
                if (CM_Get_Parent(out parent, dev, 0) != 0) return "";
                StringBuilder hubId = new StringBuilder(512);
                if (CM_Get_Device_IDW(parent, hubId, hubId.Capacity, 0) != 0) return "";
                string hubPath = @"\\?\" + hubId.ToString().Replace('\\', '#') + "#{f18a0e88-c30c-11d0-8815-00a0c906bed8}";
                IntPtr h = CreateFileW(hubPath, 0x40000000u, 3u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);
                if (h == (IntPtr)(-1) || h == IntPtr.Zero) return "";
                try
                {
                    byte[] buf = new byte[16];
                    BitConverter.GetBytes(port).CopyTo(buf, 0);
                    BitConverter.GetBytes(16).CopyTo(buf, 4);
                    BitConverter.GetBytes(7).CopyTo(buf, 8);
                    int ret;
                    if (!DeviceIoControl(h, 0x22045Cu, buf, buf.Length, buf, buf.Length, out ret, IntPtr.Zero))
                        return "";
                    uint flags = BitConverter.ToUInt32(buf, 12);
                    if ((flags & 4u) != 0) return "USB 3.2";
                    if ((flags & 1u) != 0) return "USB 3.0";
                    isUsb2 = true;
                    return "USB 2.0";
                }
                finally { CloseHandle(h); }
            }
            catch (Exception) { return ""; }
        }

        static readonly string[] VirtualAdapterHints = {
            "tailscale", "wireguard", "wintun", "tap-windows", "openvpn", "zerotier",
            "nordlynx", "cloudflare", "hyper-v", "vethernet", "vmware", "virtualbox",
            "virtual ", "loopback", "tunnel", "vpn"
        };

        static bool IsVirtualOrTunnel(NetworkInterface ni)
        {
            if (ni.NetworkInterfaceType == NetworkInterfaceType.Loopback ||
                ni.NetworkInterfaceType == NetworkInterfaceType.Tunnel ||
                ni.NetworkInterfaceType == NetworkInterfaceType.Ppp)
                return true;
            string hay = ((ni.Description ?? "") + " " + (ni.Name ?? "")).ToLowerInvariant();
            foreach (string hint in VirtualAdapterHints)
                if (hay.Contains(hint)) return true;
            return false;
        }

        public static List<Adapter> Adapters()
        {
            List<Adapter> found = new List<Adapter>();
            try
            {
                foreach (NetworkInterface ni in NetworkInterface.GetAllNetworkInterfaces())
                {
                    if (ni.OperationalStatus != OperationalStatus.Up) continue;
                    if (IsVirtualOrTunnel(ni)) continue;
                    IPInterfaceProperties props;
                    try { props = ni.GetIPProperties(); }
                    catch (Exception) { continue; }
                    int mtu = 0;
                    try
                    {
                        IPv4InterfaceProperties v4 = props.GetIPv4Properties();
                        if (v4 != null) mtu = QueryIpv4NlMtu(v4.Index, v4.Mtu);
                    }
                    catch (Exception) { }
                    long speed = 0;
                    try { speed = ni.Speed; } catch (Exception) { }
                    string mac = "";
                    try
                    {
                        byte[] raw = ni.GetPhysicalAddress().GetAddressBytes();
                        List<string> hex = new List<string>();
                        foreach (byte b in raw) hex.Add(b.ToString("x2"));
                        mac = string.Join(":", hex.ToArray());
                    }
                    catch (Exception) { }
                    bool usb2;
                    string usbSpeed = QueryUsbSpeed(ni.Id, out usb2);
                    foreach (UnicastIPAddressInformation ua in props.UnicastAddresses)
                    {
                        if (ua.Address.AddressFamily != AddressFamily.InterNetwork) continue;
                        Adapter a = new Adapter();
                        a.Address = ua.Address.ToString();
                        a.Wired = ni.NetworkInterfaceType == NetworkInterfaceType.Ethernet;
                        a.Mbit = speed > 0 ? (int)(speed / 1000000) : 0;
                        a.Mtu = mtu;
                        a.Name = ni.Description;
                        a.Mac = mac;
                        a.UsbSpeed = usbSpeed;
                        a.Usb2 = usb2;
                        found.Add(a);
                    }
                }
            }
            catch (Exception) { }
            return found;
        }

        [DllImport("iphlpapi.dll")]
        static extern int GetIpInterfaceEntry(byte[] row);

        /// <summary>Queries MIB_IPINTERFACE_ROW.NlMtu via iphlpapi!GetIpInterfaceEntry (same API as
        /// netsh interface ipv4 show subinterfaces). Fixes .NET IPv4InterfaceProperties.Mtu returning
        /// stale 1500 on Marvell AQtion / Aquantia 10GbE and certain NDIS 6 drivers.</summary>
        static int QueryIpv4NlMtu(int ifIndex, int fallback)
        {
            if (ifIndex <= 0) return fallback;
            try
            {
                byte[] row = new byte[256];
                BitConverter.GetBytes((ushort)2).CopyTo(row, 0);          // AF_INET
                BitConverter.GetBytes((uint)ifIndex).CopyTo(row, 16);     // InterfaceIndex
                if (GetIpInterfaceEntry(row) == 0)
                {
                    uint nlMtu = BitConverter.ToUInt32(row, 152);         // offsetof(MIB_IPINTERFACE_ROW, NlMtu) on x64
                    if (nlMtu >= 576 && nlMtu <= 65535) return (int)nlMtu;
                }
            }
            catch (Exception) { }
            return fallback;
        }

        static string Subnet(string address)
        {
            int dot = address.LastIndexOf('.');
            return dot < 0 ? address : address.Substring(0, dot + 1);
        }

        /// <summary>The address Windows would send to remote from.</summary>
        static string SourceFor(string remote)
        {
            try
            {
                using (Socket probe = new Socket(AddressFamily.InterNetwork, SocketType.Dgram, ProtocolType.Udp))
                {
                    probe.Connect(IPAddress.Parse(remote), 9);
                    return ((IPEndPoint)probe.LocalEndPoint).Address.ToString();
                }
            }
            catch (Exception)
            {
                return null;
            }
        }

        /// <summary>The PC's address on remote's /24, which ties a connection to that link.</summary>
        public static string LocalFor(string remote, List<Adapter> adapters)
        {
            string net = Subnet(remote);
            foreach (Adapter a in adapters)
                if (a.Address.StartsWith(net)) return a.Address;
            string source = SourceFor(remote);
            return source != null && source.StartsWith(net) ? source : null;
        }

        /// <summary>The first of these PC addresses a connection to remote:port can be made from.</summary>
        static string AnswersFrom(List<string> locals, string remote, int port)
        {
            if (locals.Count == 0) return null;
            bool[] ok = new bool[locals.Count];
            Task[] tasks = new Task[locals.Count];
            for (int i = 0; i < locals.Count; i++)
            {
                int n = i;
                tasks[i] = Task.Factory.StartNew(delegate { ok[n] = Proto.Reachable(locals[n], remote, port, 400); });
            }
            try { Task.WaitAll(tasks, 800); } catch (Exception) { }
            for (int i = 0; i < locals.Count; i++)
                if (ok[i]) return locals[i];
            return null;
        }

        /// <summary>The receiver's status line by lane: "RTL#2" -> { chip, state }.
        /// Adapters it didn't find are left out.</summary>
        public static Dictionary<string, string[]> LaneParts(string status)
        {
            Dictionary<string, string[]> found = new Dictionary<string, string[]>();
            foreach (string raw in (status ?? "").Split(';'))
            {
                string part = raw.Trim();
                if (part.Length == 0 || part.EndsWith("not plugged in") || part.EndsWith("not built in") || part.EndsWith("unplugged"))
                    continue;
                if (part.StartsWith("CDC-")) continue;   // 0.46: NCM/ECM lanes are read by NcmParts (their VID:PID colon is not a name/state split)
                int colon = part.IndexOf(':');
                if (colon < 0) continue;
                string name = part.Substring(0, colon).Trim();
                string state = part.Substring(colon + 1).Trim();
                int copy = 1;
                int hash = name.LastIndexOf(" #");
                if (hash >= 0)
                {
                    int number;
                    if (int.TryParse(name.Substring(hash + 2), out number)) copy = number;
                    name = name.Substring(0, hash);
                }
                string kind = name.StartsWith("RTL") ? "RTL" : name.StartsWith("AX") ? "AX" : name;
                name = name.Replace(" (UNTESTED on PS5)", "").Trim();
                found[kind + "#" + copy] = new string[] { name, state };
            }
            return found;
        }

        /// <summary>0.46: the receiver's CDC-NCM / CDC-ECM lanes from its status line, keyed by lane
        /// number (1..3). Each segment reads "CDC-NCM (0bda:8153 SS) at 10.0.7.2"; the third octet
        /// (7/8/9) gives the lane. Value is { display name incl. VID:PID, the raw segment }.</summary>
        public static Dictionary<int, string[]> NcmParts(string status)
        {
            Dictionary<int, string[]> found = new Dictionary<int, string[]>();
            foreach (string raw in (status ?? "").Split(';'))
            {
                Match m = Regex.Match(raw.Trim(), @"^(CDC-(?:NCM|ECM)\s*\([^)]*\))\s*at\s*10\.0\.(\d+)\.2");
                if (!m.Success) continue;
                int octet;
                if (!int.TryParse(m.Groups[2].Value, out octet)) continue;
                int copy = octet == 12 ? 4 : octet - 6;     // 7 -> #1, 8 -> #2, 9 -> #3, 12 -> #4
                if (copy < 1 || copy > 4) continue;
                found[copy] = new string[] { m.Groups[1].Value, raw.Trim() };
            }
            return found;
        }

        /// <summary>A number the receiver gives in a lane's state, e.g. @"MTU (\d+)"; 0 when absent.</summary>
        public static int StateNumber(string state, string pattern)
        {
            Match m = Regex.Match(state ?? "", pattern);
            return m.Success ? int.Parse(m.Groups[1].Value) : 0;
        }

        public static int LinkMbit(string state)
        {
            Match m = Regex.Match(state ?? "", @"(\d+) Mbit/s link");
            return m.Success ? int.Parse(m.Groups[1].Value) : 0;
        }

        static string SpeedKind(int mbit)
        {
            if (mbit >= 10000) return "10 GbE";
            if (mbit >= 5000) return "5 GbE";
            if (mbit >= 2500) return "2.5 GbE";
            if (mbit >= 1000) return "1 GbE";
            if (mbit > 0) return mbit + " Mbit";
            return "Ethernet";
        }

        /// <summary>What Turbo measured each kind of link at (pw_bonded.LINK_ESTIMATE_MB).</summary>
        /// <summary>0.34: the fewest links, fastest first, that together carry the drive's write speed with a
        /// fifth to spare: more links than that only queue for the drive (the internal drive, 2026-11-25: three
        /// fast links took turns at its ~200 MB/s, each showing 0 or a burst). All of them when even all
        /// together carry less.</summary>
        public static List<Route> ForDrive(List<Route> routes, int driveMb)
        {
            List<Route> sorted = new List<Route>(routes);
            sorted.Sort(delegate(Route a, Route b) { return b.EstimateMb.CompareTo(a.EstimateMb); });
            List<Route> chosen = new List<Route>();
            double carried = 0;
            foreach (Route r in sorted)
            {
                if (carried >= driveMb * 1.2) break;
                chosen.Add(r);
                carried += r.EstimateMb > 0 ? r.EstimateMb : 50;
            }
            return chosen;
        }

        static double Estimate(Route r)
        {
            if (r.Usb) return 180;
            if (r.OnUsb2) return 40;
            if (r.Name.StartsWith("RTL8159")) return 1000;
            if (r.Name.StartsWith("RTL8157")) return 590;
            if (r.Name.StartsWith("RTL8156")) return 290;
            if (r.Name.StartsWith("AX")) return 110;
            if (r.Wifi) return 15;
            return 110;                                   // the PS5's own Ethernet port
        }

        static int DefaultThreads(Route r, bool others)
        {
            // 0.8: 16 on a 5 / 10 GbE lane, 12 on 2.5 GbE, 8 on the bridge cable, 4 on a 1 Gbit link,
            // 2 on Wi-Fi. A link sends about half as many large files at once (BigSlots), so two
            // connections work each file: while the PS5 writes one piece the next is on its way.
            if (r.Usb) return 8;
            if (r.OnUsb2) return 3;          // a USB 2.0 port carries 480 Mbit/s at most
            if (r.Name.StartsWith("RTL8157") || r.Name.StartsWith("RTL8159")) return 16;
            if (r.Name.StartsWith("RTL8156")) return 12;
            if (r.Wifi) return others ? 2 : 4;
            return 4;
        }

        static Route Lane(string remote, string local, bool rtl, int copy, Dictionary<string, string[]> lanes, List<Adapter> adapters)
        {
            Route r = new Route();
            r.Remote = remote;
            r.Local = local;
            r.Lane = true;
            string[] part;
            lanes.TryGetValue((rtl ? "RTL#" : "AX#") + copy, out part);
            string chip = part != null ? part[0] : (rtl ? RtlHomeChips[Math.Min(copy, RtlHomeChips.Length) - 1] : "AX88179");
            bool home = !rtl || chip.StartsWith(RtlHomeChips[Math.Min(copy, RtlHomeChips.Length) - 1]);
            r.Name = chip + (copy > 1 && (!rtl || !home) ? " #" + copy : "");
            r.State = part != null ? part[1] : "";
            r.Mbit = LinkMbit(r.State);
            r.Mtu = StateNumber(r.State, @"MTU (\d+)");
            r.FrameAvg = StateNumber(r.State, @"frames average (\d+) bytes");
            if (r.Mbit == 0)
                foreach (Adapter a in adapters)
                    if (a.Address == local) r.Mbit = a.Mbit;
            r.Kind = SpeedKind(r.Mbit);
            // the receiver says which bus the adapter is on: "adapter on USB 2.0"
            if (r.State.IndexOf("on USB 2", StringComparison.OrdinalIgnoreCase) >= 0)
            {
                r.OnUsb2 = true;
                r.Mbit = r.Mbit > 0 ? Math.Min(r.Mbit, 480) : 480;
                r.Kind = "480 Mbit (USB 2.0)";
            }
            return r;
        }

        /// <summary>0.46: builds a CDC-NCM / CDC-ECM lane route. Standard 1500-byte MTU, so it never
        /// trips the "small frames / Configure dongles" jumbo check. The VID:PID detail rides in the name.</summary>
        static Route NcmLane(string remote, string local, int copy, Dictionary<int, string[]> ncm, List<Adapter> adapters)
        {
            Route r = new Route();
            r.Remote = remote;
            r.Local = local;
            r.Lane = true;
            string[] part;
            ncm.TryGetValue(copy, out part);
            string label = part != null ? part[0] : "CDC-NCM";
            r.Name = label + (copy > 1 ? " #" + copy : "");
            r.State = "";                                   // the VID:PID detail is already in the name
            r.Mtu = 1500;                                   // standard MTU: no jumbo on NCM/ECM lanes
            foreach (Adapter a in adapters)
                if (a.Address == local) r.Mbit = a.Mbit;
            r.Kind = r.Mbit > 0 ? SpeedKind(r.Mbit) : "USB Ethernet";
            return r;
        }

        /// <summary>Every link the PC has to the PS5 at host: the receiver's USB adapter lanes
        /// (Realtek, AX88179), the PS5's own Ethernet port when it is cabled to the PC, and the
        /// home network. status is the receiver's status line ("" when it isn't known).</summary>
        public static List<Route> Detect(string host, string status)
        {
            return Detect(host, status, null);
        }

        /// <summary>trace, when given, gets a line for every PC port and every check made: what
        /// the log shows when a link that should be there isn't.</summary>
        public static List<Route> Detect(string host, string status, List<string> trace)
        {
            if (trace == null) trace = new List<string>();
            List<Adapter> adapters = Adapters();
            Dictionary<string, string[]> lanes = LaneParts(status);
            List<Route> routes = new List<Route>();
            foreach (Adapter a in adapters)
                trace.Add("PC port " + a.Address + ": " + (a.Mbit > 0 ? a.Mbit + " Mbit/s" : "speed unknown") + ", MTU " + a.Mtu + (a.UsbSpeed.Length > 0 ? ", " + a.UsbSpeed : "") + ", " + a.Name);

            string direct = LocalFor(DirectPs5, adapters);
            if (direct != null && host != DirectPs5)
            {
                Route r = new Route();
                r.Remote = DirectPs5; r.Local = direct; r.Name = "PS5 Ethernet";
                routes.Add(r);
            }
            // PC ports on 169.254.x.x (no DHCP answered yet): the fast ones are a Realtek
            // lane's, the others the AX88179's or the PS5's own port
            List<string> linkLocals = new List<string>();
            foreach (Adapter a in adapters)
                if (a.Address.StartsWith("169.254.")) linkLocals.Add(a.Address);
            if (linkLocals.Count == 0)
            {
                // Windows doesn't always list a port's 169.254 address: ask which it would send from
                string source = SourceFor(DirectLinkLocal);
                if (source != null && source.StartsWith("169.254.")) linkLocals.Add(source);
            }
            if (direct != null) trace.Add("PS5 Ethernet: the PC is on its 10.0.0.x link at " + direct);
            else if (linkLocals.Count == 0) trace.Add("PS5 Ethernet: not looked for, because no PC port has a 169.254.x.x or 10.0.0.x address (is the cable in, and that PC port on automatic addressing?)");
            if (direct == null && linkLocals.Count > 0)
            {
                string stock = AnswersFrom(linkLocals, DirectLinkLocal, Proto.Port);
                trace.Add("PS5 Ethernet (" + DirectLinkLocal + "): " + (stock != null ? "answers from the PC's " + stock : "no answer from the PC's " + string.Join(", ", linkLocals.ToArray())));
                if (stock != null)
                {
                    Route r = new Route();
                    r.Remote = DirectLinkLocal; r.Local = stock; r.Name = "PS5 Ethernet";
                    routes.Add(r);
                    linkLocals.Remove(stock);
                }
            }
            List<string> fast = new List<string>(), slow = new List<string>();
            foreach (string address in linkLocals)
            {
                int mbit = 0;
                foreach (Adapter a in adapters)
                    if (a.Address == address) mbit = a.Mbit;
                if (mbit >= RtlMinMbit) fast.Add(address); else slow.Add(address);
            }
            // 0.31: the address typed may be an adapter's own (the PS5's Wi-Fi and Ethernet off). Receiver 90
            // answers the service port there too, so that adapter is the fast link it is, not a "home network".
            bool hostIsLane = false;
            HashSet<string> usedLocals = new HashSet<string>();
            for (int pass = 0; pass < 2; pass++)
            {
                bool rtl = pass == 0;
                string[] set = rtl ? RtlLanes : AxLanes;
                string[] llSet = rtl ? RtlLinkLocals : AxLinkLocals;
                for (int n = 0; n < set.Length; n++)
                {
                    string local = LocalFor(set[n], adapters);
                    if (local != null)
                    {
                        routes.Add(Lane(set[n], local, rtl, n + 1, lanes, adapters));
                        usedLocals.Add(local);
                        if (host == set[n]) hostIsLane = true;
                    }
                    else if (local == null)
                    {
                        // Only probe link-local if this slot is reported by the receiver (or copy 1 when status unknown)
                        string key = (rtl ? "RTL#" : "AX#") + (n + 1);
                        if (lanes.Count > 0 && !lanes.ContainsKey(key)) continue;
                        if (lanes.Count == 0 && n > 0) continue;
                        List<string> cand = new List<string>();
                        foreach (string ip in (rtl ? fast : slow))
                            if (!usedLocals.Contains(ip)) cand.Add(ip);
                        if (rtl && cand.Count == 0)
                            foreach (string ip in slow)
                                if (!usedLocals.Contains(ip)) cand.Add(ip);
                        string lane = llSet[n];
                        string found = AnswersFrom(cand, lane, Proto.Port);
                        if (found != null)
                        {
                            routes.Add(Lane(lane, found, rtl, n + 1, lanes, adapters));
                            usedLocals.Add(found);
                            if (host == lane) hostIsLane = true;
                        }
                    }
                }
            }
            // 0.46: CDC-NCM / CDC-ECM universal USB Ethernet lanes. Only shown when the receiver
            // actually reports a CDC-NCM/ECM adapter in its status line (i.e. not claimed by RTL/AX),
            // or when status is unknown and the PC has a real 10.0.7/8/9/12.x lease or live answer.
            Dictionary<int, string[]> ncm = NcmParts(status);
            List<string> ncmLocals = new List<string>();
            foreach (string ip in fast) if (!usedLocals.Contains(ip)) ncmLocals.Add(ip);
            foreach (string ip in slow) if (!usedLocals.Contains(ip)) ncmLocals.Add(ip);
            for (int n = 0; n < NcmLanes.Length; n++)
            {
                bool reported = ncm.ContainsKey(n + 1);
                if (!string.IsNullOrEmpty(status) && !reported) continue;
                string remote = NcmLanes[n];
                string local = LocalFor(remote, adapters);
                if (local == null && ncmLocals.Count > 0)
                {
                    string ll = NcmLinkLocals[n];
                    string found = AnswersFrom(ncmLocals, ll, Proto.Port);
                    if (found != null) { local = found; remote = ll; }
                }
                if (local != null && !usedLocals.Contains(local))
                {
                    routes.Add(NcmLane(remote, local, n + 1, ncm, adapters));
                    usedLocals.Add(local);
                    if (host == remote) hostIsLane = true;
                }
            }
            // 0.30: a Realtek adapter on a network switch or router. Receiver 89 (with "Dongles on a network
            // switch" ticked) takes an address from the network's DHCP server and says it in its status
            // line: ", network 192.168.1.57". The connection goes from whichever PC port is on that network.
            foreach (KeyValuePair<string, string[]> lane in lanes)
            {
                if (!lane.Key.StartsWith("RTL#")) continue;
                Match given = Regex.Match(lane.Value[1], @"network (\d+\.\d+\.\d+\.\d+)");
                int copy;
                if (!given.Success || !int.TryParse(lane.Key.Substring(4), out copy) || copy < 1 || copy > RtlLanes.Length) continue;
                string address = given.Groups[1].Value;
                bool cabled = false;                  // the same adapter, reached at its fixed address already
                foreach (Route r in routes)
                    if (r.Lane && r.Remote == RtlLanes[copy - 1]) cabled = true;
                if (cabled) continue;
                Adapter best = null;
                foreach (Adapter nic in adapters)
                    if (nic.Wired && nic.Address.StartsWith(Subnet(address)) && (best == null || nic.Mbit > best.Mbit)) best = nic;
                string localLan = LocalFor(address, adapters);
                if (best != null && best.Address != localLan && Proto.Reachable(best.Address, address, Proto.Port, 600)) localLan = best.Address;
                Route onNetwork = Lane(address, localLan, true, copy, lanes, adapters);
                onNetwork.OnNetwork = true;
                routes.Add(onNetwork);
                if (address == host) hostIsLane = true;
                trace.Add(onNetwork.Name + ": on a network, at " + address + " (given by its DHCP server)");
            }
            if (hostIsLane)
            {
                trace.Add("the address typed, " + host + ", is an adapter's own: no home network link beside it");
            }
            else
            {
                Route homeRoute = new Route();
                homeRoute.Remote = host;
                homeRoute.Local = LocalFor(host, adapters);
                homeRoute.Wifi = true;
                homeRoute.Name = "家庭网络";
                foreach (Route laneRoute in routes)
                {
                    if (!laneRoute.OnNetwork || laneRoute.Local != homeRoute.Local) continue;
                    foreach (Adapter nic in adapters)
                    {
                        if (!nic.Wired || nic.Address == laneRoute.Local || !nic.Address.StartsWith(Subnet(host))) continue;
                        if (!Proto.Reachable(nic.Address, host, Proto.Port, 700)) continue;
                        homeRoute.Local = nic.Address;
                        break;
                    }
                }
                foreach (Route other in routes)
                    if (other.Lane && !String.IsNullOrEmpty(other.Local) && !String.IsNullOrEmpty(homeRoute.Local) && other.Local != homeRoute.Local && other.Remote != homeRoute.Remote) homeRoute.SeparateWiredPath = true;
                routes.Add(homeRoute);
            }

            // USB bridge cables on this PC, up to the four the receiver drives: they lead the list
            int cables = Math.Min(UsbPipe.Plugged(), 4);
            trace.Add("USB bridge cables plugged into the PC: " + cables);
            for (int i = cables - 1; i >= 0; i--)
            {
                Route cable = new Route();
                cable.Usb = true;
                cable.UsbIndex = i;
                cable.Lane = true;
                cable.Remote = i == 0 ? "usb" : "usb" + (i + 1);
                cable.Name = "USB bridge" + (i > 0 ? " " + (i + 1) : "");
                cable.Kind = "USB cable";
                routes.Insert(0, cable);
            }
            foreach (Route r in routes)
                trace.Add("link " + r.Name + ": PS5 " + r.Remote + " from the PC's " + (r.Local ?? (r.Usb ? "USB port" : "default route")));
            foreach (Route r in routes)
            {
                if (r.Local != null)
                {
                    foreach (Adapter a in adapters)
                        if (a.Address == r.Local) { r.LocalMbps = a.Mbit; r.LocalWired = a.Wired; r.LocalModel = a.Name; r.LocalMtu = a.Mtu; r.LocalUsb = a.UsbSpeed; r.LocalUsb2 = a.Usb2; break; }
                }
                if (r.Wifi)
                {
                    // the PC port's line rate says nothing about this link: the PS5's end is
                    // its Wi-Fi (or its Ethernet through the router), so no rate is shown
                    r.Kind = "Wi-Fi / LAN";
                }
                else if (!r.Lane)
                {
                    foreach (Adapter a in adapters)
                        if (a.Address == r.Local) r.Mbit = a.Mbit;
                    r.Kind = SpeedKind(r.Mbit);
                }
                if (r.OnNetwork) r.Kind += " 经交换机";
                r.Threads = DefaultThreads(r, routes.Count > 1);
                r.EstimateMb = Estimate(r);
                // large files a link sends at once, about one per 300 MB/s (Turbo 6.09's numbers)
                r.Fast = r.Usb || (r.Lane && r.Name.StartsWith("RTL") && !r.OnUsb2);
                bool fiveGig = r.Name.StartsWith("RTL8157") || r.Name.StartsWith("RTL8159");
                r.BigSlots = r.Usb ? 2 : fiveGig ? 8 : r.Name.StartsWith("RTL8156") ? 4 : 1;
                // Turbo sends a folder of files in its own 4-8 MB pieces; piece_mb 32 is only for one huge file.
                // 0.11: 8 MB pieces on the fast lanes. With 32 MB and 16 MB pieces the receiver held about 770 MB of
                // pieces at once and the PS5 kernel stalled it ("FMEM allocation timeout") each time it passed about 1.2 GB.
                // 0.14: 12 MB on the 5 GbE lane (0.13 had 16 MB, which brought the memory stalls back; 8 MB stays on the 2.5 GbE lane).
                r.PieceBytes = fiveGig ? 12 * 1024 * 1024 : (!r.Usb && r.Name.StartsWith("RTL8156")) ? 8 * 1024 * 1024 : Proto.ChunkSize;
                // 0.12: the 5 GbE and 2.5 GbE lanes and the USB bridge cable send a second piece while the PS5
                // writes the first, so the link isn't idle during the write (Turbo's sliding window, at 2).
                r.Ahead = (r.Usb || ((fiveGig || r.Name.StartsWith("RTL8156")) && !r.OnUsb2)) ? 2 : 1;
                if (AppAhead > 0) r.Ahead = r.Ahead >= 2 ? AppAhead : Math.Max(1, AppAhead / 2);
            }
            return routes;
        }

        /// <summary>Marks each route Up or not, all asked at once.</summary>
        public static void Check(List<Route> routes)
        {
            Task[] tasks = new Task[routes.Count];
            for (int i = 0; i < routes.Count; i++)
            {
                Route r = routes[i];
                tasks[i] = Task.Factory.StartNew(delegate
                {
                    if (!r.Usb)
                    {
                        r.Up = Proto.Reachable(r.Local, r.Remote, r.Port, r.Lane ? 500 : 1500);
                        return;
                    }
                    try
                    {
                        // the receiver answers on the cable only while it is reading it
                        r.State = UsbPipe.Ping(r.UsbIndex).Ends();
                        r.Up = true;
                    }
                    catch (Exception e)
                    {
                        r.Up = false;
                        r.State = e.Message;
                    }
                });
            }
            try { Task.WaitAll(tasks, 6000); } catch (Exception) { }
        }

        /// <summary>The links a send uses. File data goes over one kind of link: the USB adapter
        /// lanes when one answers, else the PS5's own networking. Both kinds busy at once has
        /// powered the PS5 off (Turbo, 2026-10), so the PS5's Ethernet and Wi-Fi join the lanes
        /// only when their boxes are ticked.</summary>
        public static List<Route> Choose(List<Route> routes, bool ethernetToo, bool wifiToo)
        {
            List<Route> lanes = new List<Route>(), own = new List<Route>(), extra = new List<Route>();
            foreach (Route r in routes)
            {
                if (!r.Enabled || !r.Up) continue;
                if (r.Lane) lanes.Add(r);
                else
                {
                    own.Add(r);
                    if (r.Wifi ? wifiToo : ethernetToo) extra.Add(r);
                }
            }
            if (lanes.Count == 0) return own;
            lanes.AddRange(extra);
            return lanes;
        }
    }
}


