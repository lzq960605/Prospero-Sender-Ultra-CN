// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra 0.33: "Install to PS5 internal drive" and "Install to PS5 M.2" for .pkg and
// .fpkg files. The pkg is sent like any file, into the install folder of the drive picked; then the
// receiver (Prospero Receiver App 0.15, receiver 91) asks Sony's installer to install it and skips
// Sony's slow copy: it pauses the download, moves the pkg onto Sony's staging file (a rename on one
// drive, nothing copied), marks every piece in and resumes it ("finst" and "fstat" on the service
// port, the app's src/playgo_fill.c). An M.2 pkg goes in through a link in /data (receiver 84's
// "llink"): Sony's installer refuses a source on /mnt/ext1.
using System;
using System.IO;
using System.Text;
using System.Threading;

namespace PSUltra
{
    static class Installer
    {
        public const string InternalDir = "/data/prospero-sender/install";
        public const string M2Dir = "/mnt/ext1/prospero-sender/install";
        public const string StatusPath = "/data/prospero-sender/fast-install.txt";

        // the receiver's fast install states (playgo_fill.c, PF_*)
        const int WaitTask = 1, Pausing = 2, PauseByHand = 3, Moving = 4, Resuming = 5, ResumeByHand = 6,
                  Finishing = 7, Done = 8, Failed = 9, Slow = 10;

        public static bool IsPkg(string path)
        {
            string ext = Path.GetExtension(path ?? "");
            return string.Equals(ext, ".pkg", StringComparison.OrdinalIgnoreCase) ||
                   string.Equals(ext, ".fpkg", StringComparison.OrdinalIgnoreCase);
        }

        /// <summary>0.37: the name a pkg gets on the PS5 when it is to be installed. Sony's installer refuses a
        /// pkg whose name has spaces or brackets (0x80f00100: "Grand Theft Auto VI [PPSA38500] [v01.002].pkg",
        /// 2026-11-27; the same file as PPSA38500_GTA_VI.pkg was taken), so everything but letters, digits,
        /// '-', '_' and '.' becomes '_' (one '_' for a run of them, none at the ends). Names Sony gives
        /// (UP1004-PPSA03527_00-GTATHREE00000001-A0100-V0100.pkg) are unchanged.</summary>
        public static string SafePkgName(string name)
        {
            string ext = Path.GetExtension(name ?? "");
            string stem = Path.GetFileNameWithoutExtension(name ?? "");
            StringBuilder b = new StringBuilder();
            foreach (char c in stem)
            {
                bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                          c == '-' || c == '_' || c == '.';
                if (ok) b.Append(c);
                else if (b.Length > 0 && b[b.Length - 1] != '_') b.Append('_');
            }
            string safe = b.ToString().Trim('_', '.');
            if (safe.Length == 0) safe = "game";
            if (safe.Length > 120) safe = safe.Substring(0, 120).TrimEnd('_', '.');
            return safe + ext.ToLowerInvariant();
        }

        /// <summary>0.36: true when the local file starts with PS5-native FIH magic (\x7FFIH).</summary>
        public static bool IsFihPkg(string path)
        {
            if (!IsPkg(path)) return false;
            try
            {
                using (FileStream fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
                {
                    byte[] m = new byte[4];
                    return fs.Read(m, 0, 4) == 4 && m[0] == 0x7f && m[1] == (byte)'F' && m[2] == (byte)'I' && m[3] == (byte)'H';
                }
            }
            catch (Exception) { return false; }
        }

        /// <summary>0.37: where a PS5-native pkg's FIH/SC tail begins, from its header (the PlayGo Chunk's length
        /// at 0x18, the tail's offset at 0x58; the tail begins at 65536 + that length). 0: not known.</summary>
        public static long FihTailOffset(string path, long size)
        {
            try
            {
                using (FileStream fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
                {
                    byte[] h = new byte[0x60];
                    if (fs.Read(h, 0, h.Length) != h.Length || h[0] != 0x7f || h[1] != (byte)'F' || h[2] != (byte)'I' || h[3] != (byte)'H') return 0;
                    long chunk = BitConverter.ToInt64(h, 0x18), tail = BitConverter.ToInt64(h, 0x58);
                    if (tail != chunk + 65536 || tail % 65536 != 0 || tail <= 65536 || tail >= size) return 0;
                    return tail;
                }
            }
            catch (Exception) { return 0; }
        }

        static string Join(string folder, string name)
        {
            return folder.EndsWith("/") ? folder + name : folder + "/" + name;
        }

        /// <summary>The message line of the receiver's fast-install.txt (its second line), or "".</summary>
        static string Message(Svc svc)
        {
            try
            {
                byte[] data = svc.Read(StatusPath, 0);
                if (data == null) return "";
                string[] lines = Encoding.UTF8.GetString(data).Split('\n');
                return lines.Length > 1 ? lines[1].Trim() : "";
            }
            catch (Exception) { return ""; }
        }

        /// <summary>Installs the pkgs a finished send put in folder (one at a time, as Sony's installer
        /// works). log: a line in the log; tell: a notification (title, text, problem). Returns how many
        /// were installed.</summary>
        public static int Run(string host, string folder, string[] names, bool m2, bool flipLoc, Action<string> log,
                              Action<string, string, bool> tell)
        {
            int installed = 0;
            foreach (string name in names)
            {
                string sent = Join(folder, name);
                string source = m2 ? Join(InternalDir, name) : sent;
                try
                {
                    if (One(host, sent, source, name, m2, flipLoc, log, tell)) installed++;
                }
                catch (Exception e)
                {
                    log("install " + name + ": " + e.Message);
                    tell("Install stopped: " + name, e.Message, true);
                }
            }
            return installed;
        }

        static bool One(string host, string sent, string source, string name, bool m2, bool flipLoc, Action<string> log,
                        Action<string, string, bool> tell)
        {
            uint a, b;
            using (Svc svc = new Svc(host))
            {
                if (m2)
                {
                    int linked = svc.Drive("llink", sent + "\t" + source, out a, out b);
                    if (linked != 0)
                    {
                        log("install " + name + ": the M.2's pkg couldn't be linked into " + InternalDir + ": " + Svc.Why(linked));
                        tell("Not installed: " + name, "The M.2's pkg couldn't be linked into " + InternalDir + ": " + Svc.Why(linked), true);
                        return false;
                    }
                }
                // 0.46: name the install target so the receiver flips the location key before Sony's installer runs
                string finstArg = flipLoc ? source + "\t" + (m2 ? "m2" : "internal") : source;
                int error = svc.Drive("finst", finstArg, out a, out b);
                if (error != 0)
                {
                    log("install " + name + ": " + Svc.Why(error));
                    tell("Not installed: " + name, Svc.Why(error), true);
                    return false;
                }
                if (a != 0)
                {
                    string why = "Sony's installer refused it (0x" + a.ToString("x8") + "). Homebrew pkgs install only with a pkg-signing helper loaded.";
                    log("install " + name + ": " + why);
                    tell("Not installed: " + name, why, true);
                    return false;
                }
                if (b != 0)
                {
                    string why = b == 16 ? "another fast install is still going, so this one installs at Sony's own speed"
                                         : "the fast install couldn't start (" + Svc.Why((int)b) + "), so it installs at Sony's own speed";
                    log("install " + name + ": Sony's installer took it; " + why + " (see Downloads on the PS5)");
                    tell("Installing at Sony's speed: " + name, why, true);
                    return false;
                }
                log("install " + name + ": Sony's installer took it" + (m2 ? " (from the M.2)" : ""));
            }

            // the receiver does the rest; this follows its state
            int last = -1, lastPercent = -1, failures = 0;
            DateTime began = DateTime.UtcNow;
            Svc watch = null;
            try
            {
                while (true)
                {
                    Thread.Sleep(1000);
                    int state;
                    uint detail;
                    string message;
                    try
                    {
                        if (watch == null) watch = new Svc(host);
                        uint s;
                        int error = watch.Drive("fstat", source, out s, out detail);
                        if (error != 0) throw new IOException(Svc.Why(error));
                        state = (int)s;
                        message = state != last ? Message(watch) : "";
                        failures = 0;
                    }
                    catch (Exception e)
                    {
                        if (watch != null) watch.Dispose();
                        watch = null;
                        if (++failures >= 60) throw new IOException("the PS5 stopped answering during the install (" + e.Message + "): look in Downloads");
                        continue;
                    }
                    if (state != last)
                    {
                        last = state;
                        lastPercent = -1;
                        if (message.Length > 0) log("install " + name + ": " + message);
                        if (state == PauseByHand)
                            tell("Pause the install of " + name, "In the PS5's Downloads, pause it: the receiver moves the pkg into place, then asks you to resume it.", false);
                        else if (state == ResumeByHand)
                            tell("Resume the install of " + name, "In the PS5's Downloads, resume it: " + (message.Length > 0 ? message : "it finishes at once."), false);
                    }
                    if (state == Moving && detail > 0 && detail != lastPercent && detail % 5 == 0)
                    {
                        lastPercent = (int)detail;
                        log("install " + name + ": copying onto Sony's staging file, " + detail + "%");
                    }
                    if (state == Done)
                    {
                        double seconds = (DateTime.UtcNow - began).TotalSeconds;
                        tell(name + " is installed", (message.Length > 0 ? message : "Installed") + ". It's on the PS5's home screen.", false);
                        log("install " + name + ": done, " + seconds.ToString("0") + " s after the send");
                        return true;
                    }
                    if (state == Failed || state == Slow || state == 0)
                    {
                        string why = message.Length > 0 ? message : state == 0 ? "the receiver lost track of it (was the app restarted?): look in Downloads" : "see Downloads on the PS5";
                        tell((state == Slow ? "Installing at Sony's speed: " : "Install problem: ") + name, why, true);
                        return false;
                    }
                }
            }
            finally
            {
                if (watch != null) watch.Dispose();
            }
        }
    }
}
