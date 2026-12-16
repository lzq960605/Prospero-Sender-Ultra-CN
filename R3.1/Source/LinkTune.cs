// Prospero Sender Ultra 0.37: Link tune. Finds the settings that carry the most over one Realtek lane
// (written for the RTL8159 10 GbE dongle, whose driver had never been calibrated), with nothing written
// on the PS5: every test goes to /dev/null/ on the PS5, which the receiver takes, counts and drops.
//
// One setting is changed at a time, the rest held at the best found so far (coordinate search), two
// rounds over all of them; then the best is run three more times against the starting settings.
//   On the PS5 (rtl-link.conf, read by the receiver every 2 s): ack_kb, ack_ms, wake_kb at once;
//   rx_kb_8159 / rx_kb and rx_inflight open the adapter afresh (the lane is down a few seconds).
//   On the PC: connections on the lane, pieces each keeps on the way (Ahead), the in-flight cap.
// Piece size stays as it is: 16 MB pieces stalled the PS5's memory before (Links.cs, 0.14).
// At the end the best is kept (rtl-link.conf on the PS5, settings.ini here) only if it beat the
// starting settings by 3% or more; otherwise, and on Stop or a failure, everything goes back as it was.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace PSUltra
{
    class LinkTune
    {
        const string ConfPath = "/data/prospero-sender/rtl-link.conf";
        const string SinkDir = "/dev/null/link-tune";
        const long PartBytes = 1536L << 20;          // one test file, 1.5 GB of random bytes (read from memory after the first run)
        const int Parts = 4;                         // a run sends it 4 times under 4 names: 6 GB
        const double SkipSeconds = 1.5;              // the ramp-up isn't counted
        const double KeepGain = 1.03;

        class Knob
        {
            public string Name, Key;                 // Key: an rtl-link.conf key, or "" for a PC-side knob
            public bool Reopen;                      // the lane is opened afresh to take it
            public int[] Values;
            public int Start, Best;
        }

        readonly Engine eng;
        readonly Route lane;
        string svcHost;          // where settings go: the PS5's own Wi-Fi/Ethernet when it answers, so a lane that
                                 // drops (a reopen, or the driver stopping) can't strand them; else the engine's host
        readonly Action<string> log;
        readonly CancellationTokenSource cancel = new CancellationTokenSource();
        readonly List<string> table = new List<string>();
        public string Result = "";
        public bool Running;

        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool CreateHardLink(string newName, string existing, IntPtr reserved);

        public LinkTune(Engine eng, Route lane, Action<string> log)
        {
            this.eng = eng;
            this.lane = lane;
            this.log = log;
        }

        public void Stop() { cancel.Cancel(); }

        /// <summary>The lane to tune: the fastest Realtek lane that answers (RTL8159 first).</summary>
        public static Route PickLane(List<Route> routes)
        {
            Route best = null;
            foreach (Route r in routes)
            {
                if (!r.Lane || !r.Enabled || !r.Name.StartsWith("RTL")) continue;
                if (best == null || Rank(r) > Rank(best)) best = r;
            }
            return best;
        }

        static int Rank(Route r)
        {
            return r.Name.StartsWith("RTL8159") ? 3 : r.Name.StartsWith("RTL8157") ? 2 : 1;
        }

        /// <summary>Runs the whole tune (on its own thread; about 10 to 15 minutes). Returns the summary.</summary>
        public string Run()
        {
            Running = true;
            string[] files = null;
            byte[] confBefore = null;
            List<Route> all;
            lock (eng.Gate) all = new List<Route>(eng.Routes);
            Dictionary<Route, bool> enabledBefore = new Dictionary<Route, bool>();
            foreach (Route r in all) enabledBefore[r] = r.Enabled;
            int threadsBefore = lane.Threads, aheadBefore = lane.Ahead, capBefore = eng.InFlightCapMb;
            int internalBefore = eng.InternalDriveMb;
            bool keep = false;
            svcHost = eng.Host;
            foreach (Route r in all)
                if (!r.Lane && !r.Usb && r.Up && r.Remote.Length > 0) { svcHost = r.Remote; break; }
            try
            {
                // 0.38: PC-side settings only. rtl-link.conf on the PS5 is neither read nor written: changing it mid-run
                // reopened the experimental RTL8159 driver until the PS5 ran out of USB transfer memory (errno 12),
                // and one live change was followed by a hang (2026-11-27 20:30). Lane settings are set by hand.
                Dictionary<string, int> conf = new Dictionary<string, int>();

                List<Knob> knobs = new List<Knob>();
                knobs.Add(MakeKnob("connections", "", false, new int[] { 8, 12, 16, 24, 32 }, threadsBefore));
                knobs.Add(MakeKnob("pieces ahead", "", false, new int[] { 1, 2, 3, 4 }, aheadBefore));
                knobs.Add(MakeKnob("in flight MB", "", false, new int[] { 350, 700, 1400, 2800 }, capBefore));

                // only this lane carries the tests; the internal drive's limit doesn't apply to /dev/null
                foreach (Route r in all) r.Enabled = r == lane;
                eng.InternalDriveMb = 0;

                files = MakeFiles();
                log(string.Format("link tune: {0} ({1}), about {2} runs of {3} each, to /dev/null on the PS5; nothing is written there " +
                                  "and none of the PS5's settings are touched", lane.Name, lane.Remote, 2 * knobs.Count * 3 + 7,
                                  Theme.Size(PartBytes * Parts)));

                Apply(knobs, null, conf, confBefore, false);
                double startRate = Measure(files, "starting settings", knobs);
                double bestRate = startRate;
                for (int round = 1; round <= 2; round++)
                {
                    foreach (Knob k in knobs)
                    {
                        if (k.Reopen && round > 1) continue;          // a reopen costs the PS5's USB memory: once is enough
                        foreach (int v in k.Values)
                        {
                            if (v == k.Best) continue;
                            cancel.Token.ThrowIfCancellationRequested();
                            int was = k.Best;
                            k.Best = v;
                            Apply(knobs, k, conf, confBefore, false);
                            double rate = Measure(files, k.Name + " " + v, knobs);
                            if (rate > bestRate * 1.01) bestRate = rate;     // 1%: more than a run's noise
                            else k.Best = was;
                        }
                        Apply(knobs, k, conf, confBefore, false);              // back to this knob's best before the next
                    }
                    log(string.Format("link tune: round {0} done, best so far {1:0} MB/s ({2})", round, bestRate, Describe(knobs)));
                }

                // confirm: the best three times, then the start three times (not alternating: a reopen each switch)
                double sumBest = 0, sumStart = 0;
                Apply(knobs, null, conf, confBefore, false);
                for (int i = 0; i < 3; i++) sumBest += Measure(files, "confirm best " + (i + 1), knobs);
                Apply(StartOf(knobs), null, conf, confBefore, false);
                for (int i = 0; i < 3; i++) sumStart += Measure(files, "confirm start " + (i + 1), StartOf(knobs));
                double best3 = sumBest / 3, start3 = sumStart / 3;
                keep = best3 >= start3 * KeepGain;
                if (keep)
                {
                    Apply(knobs, null, conf, confBefore, true);
                    Result = string.Format("Link tune: {0} carries {1:0} MB/s with the best settings, {2:0} MB/s with the ones it had " +
                                           "(+{3:0}%). Kept: {4}.", lane.Name, best3, start3, (best3 / start3 - 1) * 100, Describe(knobs));
                }
                else
                {
                    Result = string.Format("Link tune: {0} carries {1:0} MB/s with the settings it had; the best found ({2:0} MB/s: {3}) " +
                                           "isn't 3% better, so nothing was changed.", lane.Name, start3, best3, Describe(knobs));
                }
            }
            catch (OperationCanceledException) { Result = "Link tune stopped: the settings are back as they were."; }
            catch (Exception e) { Result = "Link tune failed (" + e.Message + "): the settings are back as they were."; }
            finally
            {
                foreach (KeyValuePair<Route, bool> p in enabledBefore) p.Key.Enabled = p.Value;
                eng.InternalDriveMb = internalBefore;
                if (!keep)
                {
                    lane.Threads = threadsBefore;
                    lane.Ahead = aheadBefore;
                    eng.InFlightCapMb = capBefore;
                    if (confBefore != null)
                        try { using (Svc svc = new Svc(svcHost)) { svc.SetTimeout(15000); svc.Write(ConfPath, confBefore); } }
                        catch (Exception e) { log("link tune: rtl-link.conf could not be put back (" + e.Message + ")"); }
                }
                if (files != null) foreach (string f in files) try { File.Delete(f); } catch (Exception) { }
                foreach (string row in table) log("link tune: " + row);
                log(Result);
                Running = false;
            }
            return Result;
        }

        public int KeptThreads { get { return lane.Threads; } }
        public int KeptCapMb { get { return eng.InFlightCapMb; } }
        public int KeptAhead { get { return lane.Ahead; } }
        public string LaneName { get { return lane.Name; } }
        public string LaneRemote { get { return lane.Remote; } }

        static Knob MakeKnob(string name, string key, bool reopen, int[] values, int start)
        {
            Knob k = new Knob();
            k.Name = name; k.Key = key; k.Reopen = reopen; k.Values = values;
            bool found = false;
            foreach (int v in values) if (v == start) found = true;
            if (!found)
            {
                List<int> list = new List<int>(values);
                list.Add(start);
                list.Sort();
                k.Values = list.ToArray();
            }
            k.Start = k.Best = start;
            return k;
        }

        static List<Knob> StartOf(List<Knob> knobs)
        {
            List<Knob> start = new List<Knob>();
            foreach (Knob k in knobs)
            {
                Knob s = new Knob();
                s.Name = k.Name; s.Key = k.Key; s.Reopen = k.Reopen; s.Values = k.Values;
                s.Start = s.Best = k.Start;
                start.Add(s);
            }
            return start;
        }

        static string Describe(List<Knob> knobs)
        {
            List<string> parts = new List<string>();
            foreach (Knob k in knobs) parts.Add(k.Name + " " + k.Best + (k.Best != k.Start ? " (was " + k.Start + ")" : ""));
            return string.Join(", ", parts.ToArray());
        }

        static int Get(Dictionary<string, int> conf, string key, int otherwise)
        {
            int v;
            return conf.TryGetValue(key, out v) ? v : otherwise;
        }

        static Dictionary<string, int> ParseConf(byte[] data)
        {
            Dictionary<string, int> conf = new Dictionary<string, int>();
            foreach (string raw in Encoding.UTF8.GetString(data).Split('\n'))
            {
                string line = raw.Trim();
                if (line.Length == 0 || line[0] == '#') continue;
                int eq = line.IndexOf('=');
                if (eq <= 0) continue;
                int v;
                if (int.TryParse(line.Substring(eq + 1).Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out v))
                    conf[line.Substring(0, eq).Trim()] = v;
            }
            return conf;
        }

        /// <summary>Sets every knob to its Best: the PC's at once; the PS5's by rewriting rtl-link.conf (its other
        /// lines kept as they were) and waiting for the receiver to take it (and for the lane after a reopen).</summary>
        void Apply(List<Knob> knobs, Knob changed, Dictionary<string, int> conf, byte[] confBefore, bool final)
        {
            foreach (Knob k in knobs)
            {
                if (k.Name == "connections") lane.Threads = k.Best;
                else if (k.Name == "pieces ahead") lane.Ahead = k.Best;
                else if (k.Name == "in flight MB") eng.InFlightCapMb = k.Best;
            }
            Dictionary<string, int> want = new Dictionary<string, int>();
            bool reopen = false;
            foreach (Knob k in knobs)
            {
                if (k.Key.Length == 0) continue;
                want[k.Key] = k.Best;
                if (k.Reopen && Get(conf, k.Key, -1) != k.Best) reopen = true;
            }
            bool differs = false;
            foreach (KeyValuePair<string, int> p in want) if (Get(conf, p.Key, -1) != p.Value) differs = true;
            if (!differs) return;
            StringBuilder text = new StringBuilder();
            HashSet<string> done = new HashSet<string>();
            foreach (string raw in Encoding.UTF8.GetString(confBefore).Split('\n'))
            {
                string line = raw.TrimEnd('\r');
                int eq = line.IndexOf('=');
                string key = eq > 0 && !line.TrimStart().StartsWith("#") ? line.Substring(0, eq).Trim() : null;
                if (key != null && want.ContainsKey(key)) { text.Append(key + " = " + want[key] + "\n"); done.Add(key); }
                else if (line.Length > 0) text.Append(line + "\n");
            }
            foreach (KeyValuePair<string, int> p in want)
                if (!done.Contains(p.Key)) text.Append(p.Key + " = " + p.Value + "\n");
            using (Svc svc = new Svc(svcHost))
            {
                svc.SetTimeout(15000);
                if (!svc.Write(ConfPath, Encoding.UTF8.GetBytes(text.ToString())))
                    throw new IOException("the PS5 didn't take rtl-link.conf");
            }
            foreach (KeyValuePair<string, int> p in want) conf[p.Key] = p.Value;
            if (final) return;
            Thread.Sleep(reopen ? 3000 : 2500);                  // the receiver reads it every 2 s
            if (reopen) WaitForLane(60);
        }

        void WaitForLane(int seconds)
        {
            Stopwatch clock = Stopwatch.StartNew();
            List<Route> one = new List<Route>();
            one.Add(lane);
            while (clock.Elapsed.TotalSeconds < seconds)
            {
                cancel.Token.ThrowIfCancellationRequested();
                Links.Check(one);
                if (lane.Up) { Thread.Sleep(2000); return; }       // up, and a moment to settle
                Thread.Sleep(1000);
            }
            throw new IOException(lane.Name + " didn't come back within " + seconds + " s after being opened afresh");
        }

        /// <summary>One run: 6 GB to /dev/null over the lane; MB/s from 1.5 s in to the end (what the PS5 took).
        /// A run that fails is tried once more (after waiting for the lane); a second failure ends the tune.</summary>
        double Measure(string[] files, string what, List<Knob> knobs)
        {
            for (int attempt = 1; ; attempt++)
            {
                cancel.Token.ThrowIfCancellationRequested();
                Job job = eng.Enqueue(files, SinkDir + "/" + (table.Count + 1));
                Stopwatch clock = null;
                double t0 = 0;
                long b0 = 0;
                bool marked = false;
                while (!job.Finished)
                {
                    if (cancel.IsCancellationRequested) job.Cancel.Cancel();
                    if (job.State == "Sending" && clock == null) clock = Stopwatch.StartNew();
                    if (clock != null && !marked && clock.Elapsed.TotalSeconds >= SkipSeconds)
                    {
                        t0 = clock.Elapsed.TotalSeconds;
                        b0 = job.DoneBytes;
                        marked = true;
                    }
                    Thread.Sleep(50);
                }
                cancel.Token.ThrowIfCancellationRequested();
                if (job.State == "Done" && marked && clock != null)
                {
                    double seconds = clock.Elapsed.TotalSeconds - t0;
                    double rate = (job.DoneBytes - b0) / 1048576.0 / Math.Max(seconds, 0.001);
                    table.Add(string.Format("{0,-28} {1,6:0} MB/s", what, rate));
                    log(string.Format("link tune: {0}: {1:0} MB/s", what, rate));
                    return rate;
                }
                if (attempt >= 2)
                    throw new IOException("two runs in a row failed (" + what + "): " + (job.Error.Length > 0 ? job.Error : job.State));
                log("link tune: " + what + " failed (" + job.Error + "), trying once more");
                WaitForLane(60);
            }
        }

        /// <summary>The test files on the PC: 1.5 GB of random bytes (nothing compresses them), and three more
        /// names for the same bytes (hard links; copies if the drive can't link), in %TEMP%.</summary>
        static string[] MakeFiles()
        {
            string folder = Path.Combine(Path.GetTempPath(), "prospero-link-tune");
            Directory.CreateDirectory(folder);
            string first = Path.Combine(folder, "part1.bin");
            if (!File.Exists(first) || new FileInfo(first).Length != PartBytes)
            {
                byte[] block = new byte[8 << 20];
                ulong x = 0x9E3779B97F4A7C15UL ^ (ulong)DateTime.UtcNow.Ticks;
                using (FileStream f = new FileStream(first, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20))
                {
                    for (long done = 0; done < PartBytes; done += block.Length)
                    {
                        for (int i = 0; i < block.Length; i += 8)
                        {
                            x ^= x << 13; x ^= x >> 7; x ^= x << 17;     // xorshift64: random enough that LZ4 gives up
                            ulong v = x;
                            for (int j = 0; j < 8; j++) { block[i + j] = (byte)v; v >>= 8; }
                        }
                        f.Write(block, 0, block.Length);
                    }
                }
            }
            string[] files = new string[Parts];
            files[0] = first;
            for (int i = 1; i < Parts; i++)
            {
                files[i] = Path.Combine(folder, "part" + (i + 1) + ".bin");
                if (File.Exists(files[i])) File.Delete(files[i]);
                if (!CreateHardLink(files[i], first, IntPtr.Zero)) File.Copy(first, files[i]);
            }
            return files;
        }
    }
}
