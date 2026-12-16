// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra: the bonded sender. A job's files go to the PS5 in pieces, each
// written where it belongs (pwrite on the PS5), over every connection of every link at
// once. Large files belong to the fast links, one file a connection, in order; small
// files travel packed together in bundles over the slow links (see BondedSend). A
// connection that drops or stalls puts its piece back for another and reconnects.
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net.Sockets;
using System.Text;
using System.Threading;

namespace PSUltra
{
    class Job
    {
        public int Id;
        public string[] Sources;        // files and folders on the PC
        public string RemoteDir;        // where they go on the PS5
        public string Name;
        public string State = "Queued"; // Queued, Scanning, Sending, Done, Failed, Stopped
        public string Error = "";
        public long TotalBytes, DoneBytes;
        public bool Download;       // 0.25: a copy from the PS5 to the PC (state "Receiving"); the engine's worker leaves it alone
        public long SentBytes;      // 0.25: file bytes handed to the links; less DoneBytes = what the PS5 has not written yet
        public int Files, FilesDone, Errors;
        public DateTime Started;
        public DateTime TransferStarted; // 0.57: UTC time when real transfer begins (after scan & Preparing)
        public long TransferBaseBytes;   // 0.57: DoneBytes already landed before real transfer began
        public double Seconds;
        public string LinksUsed = "";
        public string InstallTo;    // 0.33: "internal" or "m2": once sent, the pkgs are installed (Install.cs)
        public bool StreamInstalled; // 0.36: PS5 FIH pkg streamed directly into app.pkg (dopen/@dstream/dfin)
        public bool LinkTest;       // 0.41: a link ceiling test: part of one file to /dev/null on the PS5, sent as a fast install's body is
        public string Note = "";    // 0.41: the link ceiling test's result, for the notification
        public CancellationTokenSource Cancel = new CancellationTokenSource();
        public bool Finished { get { return State == "Done" || State == "Failed" || State == "Stopped"; } }
    }

    class SendFile
    {
        public string Local, Remote, Ext;
        public long Size, Left;
        public long StartOffset;        // 0.36: non-zero to send a slice starting here
        public long EndOffset;          // 0.36: non-zero to stop at this byte offset (else Size)
        public long ReportTotal;        // 0.36: non-zero to report this total_file_size in OP_FILE_CHUNK
        public bool NoBackHelp;         // 0.38: disable back-helping (/@dstream/: tail is FIH/SC, don't send it)
        public int MinChunkBytes;       // 0.38: minimum chunk size override (0 = use route's PieceBytes)
        public int ChunkBytes;          // 0.41: every link sends this file in pieces of exactly this size (0: each link's own)
        public int LzMiss;              // pieces that didn't shrink
        public bool LzHit;              // one did
        public bool Track;              // 0.43: a whole pkg: listed as unfinished from its first piece until its last one lands
        public int Begun;               // 0.43: 1 once its first piece has gone out (Interlocked)
    }

    class Piece
    {
        public bool Posted;         // 0.25: counted in the job's SentBytes
        public byte Op;
        public byte[] Path;
        public string PathText;
        public byte[] Data;
        public int Len;
        public long Offset, Total;
        public long Credit;             // file bytes this piece lands (a bundle's: its files' sizes)
        public SendFile File;           // null for a bundle
        public int Members;             // files in a bundle
        public bool Pooled;
        public int Fails;
        public int WireBytes;           // header + data as it went out
    }

    class Engine
    {
        public string Host = "";
        public int ReceiverVersion;
        public bool InstallLocFlip;           // 0.46: the receiver flips the PS5 install-location key for the target we name on dopen/finst (status token Proto.InstallLocToken). False: name no target, as before
        public volatile bool Preparing;       // 0.46: a stream install is in its prep phase (head+tail + dopen); the graph shows a blinking "Preparing" instead of dead air
        public volatile bool Paused;          // 0.46: pause/resume active transfer between pieces (in-flight pieces finish cleanly)
        public bool Lz4On = true;
        public int HugeWriters = 8;           // 0.19: connections the PS5 lets write into one huge file at once (4 before; settings.ini: huge_writers, 1-16)
        public int AppHugeWriters = 1;        // 0.29: with the app, one writer in a huge file (settings.ini: app_huge_writers, 1-16). The drive lab,
                                              // 2026-11-24: one writer in a file 1100 MB/s, 8 or 16 writers in one file 955-1004
        public bool HugeSend;                 // this send is one huge file (the receiver takes 4 writers on it)
        public bool AppSmallFirst = true;     // 0.23: with the app, mid-size and small files go from the start (settings.ini: app_small_first)
        public bool AppReceiver;              // 0.22: the PS5 runs Prospero Receiver App: its buffers are game memory
        public int InFlightCapMb = 700;       // 0.17: all links together keep at most this much unanswered (settings.ini: inflight_mb)
        public int InternalDriveMb = 230;     // 0.34: what the PS5's internal drive writes, MB/s: a send there takes only the links
                                              // it needs (settings.ini: internal_drive_mb; 0: every link, as before)
        public int InternalInFlightMb = 1024; // 0.34: and keeps at most this much unanswered (settings.ini: internal_inflight_mb)
        public int SendCapMb = 700;           // this send's cap: InFlightCapMb, or less to the internal drive
        public bool EthernetToo, WifiToo;
        public int ReadAheadMb = 512;
        public List<Route> Routes = new List<Route>();
        public readonly List<Job> Jobs = new List<Job>();
        public readonly object Gate = new object();
        public Action<string> Log = delegate { };
        public Action<Job> Finished = delegate { };
        /// <summary>0.37: asked (on the send's thread) when an install would leave the drive under LowSpaceWarnBytes
        /// free: the drive, what will be left, what the install needs. True: go on; false: stop, nothing sent.</summary>
        public Func<string, long, long, bool> AskLowSpace = delegate { return true; };
        public int SourceRead;                // 0.38: 0 a hard disk is read one piece at a time, front to back, an SSD by every connection
                                              // at once; 1 always one at a time; 2 always at once (settings.ini: source_read)
        public bool StreamInstall = true;     // 0.38: PS5-native pkgs stream into app.pkg (settings.ini: stream_install; 0: always the standard install)
        public int VerifyLevel;               // 0.40: how much of a fast install the PS5 reads back from its drive (settings.ini:
                                              // verify_level, 0-4: the VerifyNames below). Written to the PS5's receiver.conf
                                              // before each fast install (receiver app 0.54+; an older one checks all of it).
        public static readonly string[] VerifyNames =
        {
            "Full: during and after the transfer (safest)",
            "After the transfer: every piece",
            "After the transfer: half the pieces",
            "After the transfer: a quarter of the pieces",
            "None: no read-back (fastest)"
        };
        public static readonly string[] VerifyHelp =
        {
            "The PS5 reads every piece back from its drive while the pkg comes in, and again at the end. The default.",
            "Nothing is read back during the transfer; every piece is read back once it is over. A little faster.",
            "About half the pieces are read back at the end. A piece the drive didn't store can be missed.",
            "About a quarter of the pieces are read back at the end. A piece the drive didn't store can be missed.",
            "Nothing is read back from the drive. Each piece's checksum is still taken as it arrives, but that doesn't show what the drive stored."
        };
        static readonly int[] VerifyLive = { 1, 0, 0, 0, 0 };
        static readonly int[] VerifyPct = { 100, 100, 50, 25, 0 };
        public bool StreamCleanup = true;     // 0.38: the staging pkg is deleted once its install is done or given up (settings.ini: stream_cleanup)
        public bool CleanUnfinished = true;   // 0.43: a pkg a send began and didn't finish is deleted from the PS5 (settings.ini: unfinished_pkg_cleanup)
        // 0.41: a fast install's body goes in pieces of one size on every link (settings.ini: stream_piece_mb, 4-32).
        // Before, the 5 and 10 GbE lanes sent 12 MB pieces and the 2.5 GbE lane 8 MB. In the receiver app a piece
        // over 8 MB has its buffer mapped and unmapped for every piece (KEEP_BUFFER), and the stream buffer's blocks
        // came in two sizes that couldn't stand in for each other.
        public int StreamPieceMb = 8;
        // 0.41: and at most this much of it is on its way unanswered (settings.ini: stream_inflight_mb; 0: app_buffer_mb,
        // as before). The app answers a piece once it is in its stream buffer, so what is unanswered waits in front of
        // that buffer, in the lanes: with 10000 MB allowed, some 88 of the receiver's lane threads sat holding a piece
        // each for the whole of a 210 GB install (2026-11-30). The buffer itself (4096 MB) isn't counted here.
        public int StreamInFlightMb = 2048;
        public int LinkTestGb = 30;           // 0.41: how much of the file a link ceiling test sends (settings.ini: link_test_gb, 4-200)
        public long LowSpaceWarnBytes = 50L << 30;
        public readonly HashSet<string> LzSkipExt = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        volatile HashSet<string> lzSkipNow;   // 0.42: LzSkipExt as it stands, for LzWorth to read without a lock; null: to be copied again
        readonly Dictionary<string, int[]> lzExt = new Dictionary<string, int[]>(StringComparer.OrdinalIgnoreCase);
        readonly Dictionary<string, LinkStat> stats = new Dictionary<string, LinkStat>();
        int nextId;
        Thread worker;
        readonly AutoResetEvent wake = new AutoResetEvent(false);

        // formats packed already: never worth LZ4 (pw_bonded.LZ4_SKIP_EXT)
        static readonly string[] Packed = {
            ".pak", ".ucas", ".utoc", ".bk2", ".bik", ".usm", ".mp4", ".webm", ".mkv", ".avi", ".wmv", ".mov",
            ".wem", ".bnk", ".fsb", ".bank", ".awb", ".acb", ".ogg", ".opus", ".mp3", ".xwma", ".flac",
            ".rpf", ".forge", ".cpk", ".rmdblob", ".arc", ".zip", ".7z", ".rar", ".gz", ".xz", ".bz2", ".zst",
            ".lz4", ".cab", ".png", ".jpg", ".jpeg", ".webp", ".ktx2", ".basis", ".pkg", ".fpkg" };

        public Engine()
        {
            foreach (string ext in Packed) LzSkipExt.Add(ext);
        }

        /// <summary>A link's counters, kept by the PS5's address on it.</summary>
        public LinkStat StatFor(string remote)
        {
            lock (stats)
            {
                LinkStat s;
                if (!stats.TryGetValue(remote, out s))
                {
                    s = new LinkStat();
                    stats[remote] = s;
                }
                return s;
            }
        }

        public bool Busy
        {
            get
            {
                lock (Gate)
                    foreach (Job j in Jobs)
                        if (!j.Finished) return true;
                return false;
            }
        }

        public Job Enqueue(string[] sources, string remoteDir)
        {
            return Enqueue(sources, remoteDir, null);
        }

        public Job Enqueue(string[] sources, string remoteDir, string installTo)
        {
            Job job = new Job();
            job.Sources = sources;
            job.RemoteDir = remoteDir;
            job.InstallTo = installTo;
            job.Name = sources.Length == 1 ? System.IO.Path.GetFileName(sources[0].TrimEnd('\\', '/')) : sources.Length + " items";
            if (string.IsNullOrEmpty(job.Name)) job.Name = sources[0];
            lock (Gate)
            {
                job.Id = ++nextId;
                Jobs.Add(job);
                StartWorker();
            }
            wake.Set();
            return job;
        }

        /// <summary>0.41: a link ceiling test: the first LinkTestGb of file go to /dev/null on the PS5 (the receiver takes,
        /// counts and drops them), over the links and in the pieces a fast install's body would use.</summary>
        public Job EnqueueLinkTest(string file)
        {
            Job job = new Job();
            job.Sources = new string[] { file };
            job.RemoteDir = "/dev/null/link-ceiling";
            job.LinkTest = true;
            job.Name = "Link ceiling test: " + System.IO.Path.GetFileName(file);
            lock (Gate)
            {
                job.Id = ++nextId;
                Jobs.Add(job);
                StartWorker();
            }
            wake.Set();
            return job;
        }

        void StartWorker()          // under Gate
        {
            if (worker != null) return;
            worker = new Thread(Work);
            worker.IsBackground = true;
            worker.Name = "jobs";
            worker.Start();
        }

        // ---------------------------------------------------------------- 0.43: unfinished pkgs
        // A pkg sent as a file (a send, or the standard install's copy into the install folder) is listed in
        // unfinished-pkgs.txt beside settings.ini from its first piece until its last one has landed. A send that
        // ends any other way (cancelled, failed, or a piece this PC couldn't read) deletes what is listed, on the
        // send's own thread before the next send begins. What can't be deleted then (the PS5 doesn't answer; the
        // app was closed or this PC stopped mid-send) is deleted the next time Connect reaches that PS5. The
        // receiver can't tell itself: it sizes a big file when it opens it, so a part-sent pkg looks whole.
        // A fast install's staging pkg is listed too; its stream is not (that is Sony's app.pkg, which "dabort" ends).

        readonly object unfinishedGate = new object();
        volatile bool sweepSoon;

        static string UnfinishedFile
        {
            get { return System.IO.Path.Combine(Settings.Folder, "unfinished-pkgs.txt"); }
        }

        /// <summary>A whole pkg sent as a file: not a fast install's slices or stream, nor the link test.</summary>
        public static bool TracksPkg(SendFile f)
        {
            return f != null && Installer.IsPkg(f.Remote) && f.ReportTotal == 0 && f.StartOffset == 0 && f.EndOffset == 0 &&
                   f.Remote.StartsWith("/") && !f.Remote.StartsWith("/@") && !f.Remote.StartsWith("/dev/");
        }

        static List<string> ReadUnfinished()
        {
            try
            {
                if (File.Exists(UnfinishedFile))
                    return new List<string>(File.ReadAllLines(UnfinishedFile));
            }
            catch (Exception) { }
            return new List<string>();
        }

        void WriteUnfinished(List<string> lines)
        {
            try
            {
                Directory.CreateDirectory(Settings.Folder);
                if (lines.Count == 0) File.Delete(UnfinishedFile);
                else File.WriteAllLines(UnfinishedFile, lines.ToArray());
            }
            catch (Exception e) { Log("the list of unfinished pkgs couldn't be saved (" + e.Message + ")"); }
        }

        /// <summary>Lists remote as unfinished on this PS5 (its first piece is going out).</summary>
        public void PkgBegun(string remote)
        {
            string key = Host + "\t" + remote;
            lock (unfinishedGate)
            {
                List<string> lines = ReadUnfinished();
                if (lines.Contains(key)) return;
                lines.Add(key);
                WriteUnfinished(lines);
            }
        }

        /// <summary>remote is whole on this PS5 (its last piece landed), or is no longer this sender's to delete.</summary>
        public void PkgFinished(string remote)
        {
            string key = Host + "\t" + remote;
            lock (unfinishedGate)
            {
                List<string> lines = ReadUnfinished();
                if (lines.RemoveAll(delegate(string l) { return l == key; }) > 0) WriteUnfinished(lines);
            }
        }

        /// <summary>At Connect: what an earlier send left unfinished on this PS5 is deleted on the send thread, once
        /// no send is running.</summary>
        public void SweepSoon()
        {
            if (!CleanUnfinished) return;
            string prefix = Host + "\t";
            bool any = false;
            lock (unfinishedGate)
                foreach (string l in ReadUnfinished()) if (l.StartsWith(prefix)) { any = true; break; }
            if (!any) return;
            sweepSoon = true;
            lock (Gate) StartWorker();
            wake.Set();
        }

        /// <summary>Deletes from this PS5 every pkg listed as unfinished on it (to its drive's trash). Run on the send
        /// thread only, so no send of the same pkg can be under way. A piece the PS5 still held can make the file
        /// again just after: what was deleted is deleted once more 3 s later.</summary>
        void SweepUnfinished(string why)
        {
            if (!CleanUnfinished) return;
            string prefix = Host + "\t";
            List<string> mine = new List<string>();
            lock (unfinishedGate)
                foreach (string l in ReadUnfinished()) if (l.StartsWith(prefix)) mine.Add(l);
            if (mine.Count == 0) return;
            List<string> handled = new List<string>(), deleted = new List<string>();
            foreach (string entry in mine)
            {
                string path = entry.Substring(prefix.Length);
                long files, bytes;
                string message;
                int st;
                try
                {
                    using (Svc svc = new Svc(Host))
                    {
                        svc.SetTimeout(30000);
                        st = svc.Delete(path, out files, out bytes, out message);
                    }
                }
                catch (Exception e)
                {
                    Log("unfinished pkg " + path + " is still on the PS5: it will be deleted at the next Connect (" + e.Message + ")");
                    break;                                // the PS5 doesn't answer: the rest wait too
                }
                handled.Add(entry);
                if (st == Svc.Moved || st == Svc.DeletedInPlace)
                {
                    deleted.Add(path);
                    Log(why + ": the unfinished " + path + " was deleted from the PS5");
                }
                else if (st != Svc.Absent)
                    Log(why + ": the unfinished " + path + " couldn't be deleted from the PS5" +
                        (message.Length > 0 ? " (" + message + ")" : "") + ": delete it on the PS5 side by hand");
            }
            if (deleted.Count > 0)
            {
                Thread.Sleep(3000);
                foreach (string path in deleted)
                {
                    try
                    {
                        long files, bytes;
                        string message;
                        using (Svc svc = new Svc(Host))
                        {
                            svc.SetTimeout(30000);
                            int st = svc.Delete(path, out files, out bytes, out message);
                            if (st == Svc.Moved || st == Svc.DeletedInPlace)
                                Log("the PS5 wrote a last piece of " + path + " after it was deleted: deleted again");
                        }
                    }
                    catch (Exception) { }
                }
            }
            lock (unfinishedGate)
            {
                List<string> lines = ReadUnfinished();
                if (lines.RemoveAll(delegate(string l) { return handled.Contains(l); }) > 0) WriteUnfinished(lines);
            }
        }

        public void ClearFinished()
        {
            lock (Gate) Jobs.RemoveAll(delegate(Job j) { return j.Finished; });
        }

        void Work()
        {
            while (true)
            {
                Job job = null;
                lock (Gate)
                    foreach (Job j in Jobs)
                        if (j.State == "Queued") { job = j; break; }
                if (job == null)
                {
                    if (sweepSoon)
                    {
                        sweepSoon = false;
                        try { SweepUnfinished("left by an earlier send"); } catch (Exception) { }
                    }
                    wake.WaitOne(1000);
                    continue;
                }
                job.Started = DateTime.Now;
                DateTime began = DateTime.UtcNow;
                try
                {
                    if (job.Cancel.IsCancellationRequested) throw new OperationCanceledException();
                    Run(job);
                    job.State = "Done";
                    if (job.Errors > 0) job.Error = job.Errors + " file(s) could not be read and were skipped";
                }
                catch (OperationCanceledException)
                {
                    job.State = "Stopped";
                }
                catch (Exception e)
                {
                    job.Error = e.Message;
                    job.State = "Failed";
                    Log("send failed: " + e.Message);
                }
                DateTime t0 = job.TransferStarted != DateTime.MinValue ? job.TransferStarted : began;
                job.Seconds = (DateTime.UtcNow - t0).TotalSeconds;
                long xferBytes = Math.Max(0, job.DoneBytes - job.TransferBaseBytes);
                if (job.State == "Done")
                    Log(string.Format("{0}: {1} in {2}, {3:0} MB/s on average", job.Name, Theme.Size(job.DoneBytes),
                                      Theme.Time(job.Seconds), xferBytes / 1048576.0 / Math.Max(job.Seconds, 0.001)));
                // 0.43: a pkg this send began and didn't finish doesn't stay on the PS5
                try
                {
                    SweepUnfinished(job.State == "Stopped" ? job.Name + " was cancelled"
                                  : job.State == "Failed" ? job.Name + " didn't finish" : job.Name + ": not all of it could be read");
                }
                catch (Exception) { }
                try { Finished(job); } catch (Exception) { }
            }
        }

        /// <summary>0.37: stops a send before its first byte when the PS5's drive hasn't need bytes free and 2 GB
        /// more (so a drive is never filled to the last byte). Nothing is checked when the receiver can't say.</summary>
        bool warnedLowSpace;

        void CheckSpace(string path, long need, string name, string what)
        {
            long free, total;
            try
            {
                using (Svc svc = new Svc(Host))
                {
                    svc.SetTimeout(10000);
                    if (!svc.Space(path, out free, out total)) return;      // an older receiver
                }
            }
            catch (Exception e) { Log("free space on the PS5 not checked: " + e.Message); return; }
            long spare = 2L << 30;
            string where = path.StartsWith("/mnt/ext") ? "M.2" : path.StartsWith("/mnt/usb") ? "USB drive" : "internal drive";
            if (free >= need + spare)
            {
                Log(string.Format("free space: the PS5's {0} has {1} free of {2}; {3} needs {4}", where, Theme.Size(free),
                                  Theme.Size(total), what, Theme.Size(need)));
                if (what != "sending it" && free - need < LowSpaceWarnBytes && !warnedLowSpace)
                {
                    warnedLowSpace = true;          // once a send (not again before the fallback's check)
                    if (!AskLowSpace(where, free - need, need))
                    {
                        Log(string.Format("{0}: not installed, as asked: only {1} would be left on the PS5's {2}", name,
                                          Theme.Size(free - need), where));
                        throw new OperationCanceledException();
                    }
                    Log(string.Format("free space: {0} will be left on the {1}; going on as asked", Theme.Size(free - need), where));
                }
                return;
            }
            throw new IOException(string.Format("not enough space on the PS5's {0} for {1}: {2} needs {3} (and 2 GB to spare), " +
                                                "{4} is free of {5}. Nothing was sent.", where, name, what, Theme.Size(need),
                                                Theme.Size(free), Theme.Size(total)));
        }

        public static string Join(string folder, string name)
        {
            return folder.EndsWith("/") ? folder + name : folder + "/" + name;
        }

        void Scan(Job job, List<string> dirs, List<SendFile> files)
        {
            foreach (string source in job.Sources)
            {
                job.Cancel.Token.ThrowIfCancellationRequested();
                string name = System.IO.Path.GetFileName(source.TrimEnd('\\', '/'));
                if (string.IsNullOrEmpty(name)) name = source.Substring(0, 1);     // a whole drive: "D"
                if (Directory.Exists(source)) ScanFolder(job, source, Join(job.RemoteDir, name), dirs, files);
                else if (File.Exists(source))
                {
                    string sent = name;
                    if (job.InstallTo != null && Installer.IsPkg(name))
                    {
                        sent = Installer.SafePkgName(name);      // 0.37: Sony's installer refuses spaces and brackets
                        if (sent != name) Log("install: " + name + " goes to the PS5 as " + sent +
                                              " (Sony's installer refuses a pkg name with spaces or brackets)");
                    }
                    AddFile(new FileInfo(source), Join(job.RemoteDir, sent), files);
                }
                else
                {
                    job.Errors++;
                    Log("can't send " + source + ": this PC can't find it (moved, renamed or deleted since it was listed? " +
                        "press F5 and pick it again; a path over 260 characters can't be read either)");
                }
            }
        }

        void ScanFolder(Job job, string local, string remote, List<string> dirs, List<SendFile> files)
        {
            Stack<KeyValuePair<string, string>> todo = new Stack<KeyValuePair<string, string>>();
            todo.Push(new KeyValuePair<string, string>(local, remote));
            while (todo.Count > 0)
            {
                job.Cancel.Token.ThrowIfCancellationRequested();
                KeyValuePair<string, string> at = todo.Pop();
                dirs.Add(at.Value);
                try
                {
                    DirectoryInfo info = new DirectoryInfo(at.Key);
                    foreach (FileSystemInfo child in info.EnumerateFileSystemInfos())
                    {
                        bool folder = (child.Attributes & FileAttributes.Directory) != 0;
                        if (folder && (child.Attributes & FileAttributes.ReparsePoint) != 0) continue;   // a junction: not followed
                        if (folder) todo.Push(new KeyValuePair<string, string>(child.FullName, Join(at.Value, child.Name)));
                        else AddFile((FileInfo)child, Join(at.Value, child.Name), files);
                    }
                }
                catch (Exception e)
                {
                    job.Errors++;
                    Log("can't read " + at.Key + ": " + e.Message);
                }
            }
        }

        static void AddFile(FileInfo info, string remote, List<SendFile> files)
        {
            SendFile f = new SendFile();
            f.Local = info.FullName;
            f.Remote = remote;
            f.Size = info.Length;
            f.Left = f.Size;
            f.Ext = info.Extension;
            files.Add(f);
        }

        /// <summary>0.41: the link ceiling test. What it says: how fast this PC, the links and the PS5's receiving side
        /// carry a fast install's body when no drive is written. It is the most the links can bring with the PS5's
        /// drive idle; during an install the receiving side shares the PS5's cores with the writer.</summary>
        void RunLinkTest(Job job)
        {
            job.State = "Scanning";
            string local = job.Sources[0];
            FileInfo info = new FileInfo(local);
            if (!info.Exists) throw new IOException("this PC can't find " + local);
            int piece = StreamPieceMb << 20;
            long start = 65536L;
            long end = Math.Min(info.Length, start + ((long)LinkTestGb << 30)) & ~65535L;
            if (end - start < 64L * piece)
                throw new IOException("the link ceiling test needs a file of " + Theme.Size(64L * piece + start) + " or more (a game's pkg): " +
                                      info.Name + " is " + Theme.Size(info.Length));
            List<Route> all;
            lock (Gate) all = new List<Route>(Routes);
            if (all.Count == 0) throw new IOException("not connected to a PS5: press Connect first");
            Links.Check(all);
            List<Route> routes = Links.Choose(all, EthernetToo, WifiToo);
            if (routes.Count == 0)
                throw new IOException("no link to the PS5's receiver answers: press Connect");
            SendCapMb = InFlightCapMb;
            if (StreamInFlightMb > 0) SendCapMb = Math.Min(SendCapMb, StreamInFlightMb);
            List<string> names = new List<string>();
            int connections = 0;
            foreach (Route r in routes)
                if (r.Fast) { names.Add(r.Name + " x" + r.Threads); connections += r.Threads; }
            if (names.Count == 0) throw new IOException("the link ceiling test needs a fast link (a Realtek lane on USB 3, or the USB bridge cable)");
            job.LinksUsed = string.Join(", ", names.ToArray());
            job.TotalBytes = end - start;
            job.Files = 1;
            SendFile body = new SendFile
            {
                Local = local,
                Remote = job.RemoteDir + "/" + Installer.SafePkgName(info.Name),
                Ext = ".pkg",                   // never packed: a pkg isn't, and the test is of the links
                StartOffset = start,
                EndOffset = end,
                Size = end - start,
                Left = end - start,
                ReportTotal = info.Length,
                NoBackHelp = true,              // joined from the front, as a fast install's body
                MinChunkBytes = piece,
                ChunkBytes = piece
            };
            Log(string.Format("link ceiling test: {0} of {1} to /dev/null on the PS5 over {2}, in {3} MB pieces, at most {4} MB on its way: " +
                              "sent as a fast install's body is; nothing is written on the PS5",
                              Theme.Size(end - start), info.Name, job.LinksUsed, StreamPieceMb, SendCapMb));
            long[] before = new long[routes.Count];
            for (int i = 0; i < routes.Count; i++) before[i] = Interlocked.Read(ref routes[i].Stat.Bytes);
            job.State = "Sending";
            HugeSend = true;                    // the slow links sit it out, as they do a fast install
            BondedSend send = new BondedSend(this, job, routes);
            Stopwatch clock = Stopwatch.StartNew();
            try { send.Run(new List<string>(), new List<SendFile> { body }, false); }
            finally { HugeSend = false; }
            double seconds = Math.Max(clock.Elapsed.TotalSeconds, 0.001);
            if (job.Errors > 0) throw new IOException("this PC couldn't read all of " + local + " (the log line above says why)");
            double whole = job.DoneBytes / 1048576.0 / seconds;
            double steady = send.SteadySeconds > 1 ? send.SteadyBytes / 1048576.0 / send.SteadySeconds : whole;
            List<string> parts = new List<string>();
            for (int i = 0; i < routes.Count; i++)
            {
                long carried = Interlocked.Read(ref routes[i].Stat.Bytes) - before[i];
                if (carried > 0) parts.Add(string.Format("{0} x{1}: {2:0} MB/s", routes[i].Name, routes[i].Threads, carried / 1048576.0 / seconds));
            }
            double readSeconds = send.ReadTicks / (double)Stopwatch.Frequency;
            double readShare = 100.0 * readSeconds / Math.Max(seconds * connections, 0.001);
            double readMs = send.ReadCount > 0 ? 1000.0 * readSeconds / send.ReadCount : 0;
            job.Note = string.Format("{0:0} MB/s once it was going ({1:0} MB/s over the whole {2:0} s)", steady, whole, seconds);
            Log(string.Format("link ceiling test: {0} in {1:0.0} s: {2}", Theme.Size(job.DoneBytes), seconds, job.Note));
            Log("link ceiling test: " + string.Join(" | ", parts.ToArray()));
            Log(string.Format("link ceiling test: this PC read the file at {0:0} ms a piece; reading was {1:0}% of the connections' time{2}",
                              readMs, readShare,
                              readShare >= 35 ? ": the drive the file is on may be what held this test back (try a file on a faster drive)" : ""));
            Log("link ceiling test: this is with the PS5's drive idle. During an install its receiving side shares the PS5's cores with the " +
                "writer, so an install can be slower than this, never faster.");
        }

        void Run(Job job)
        {
            if (job.LinkTest) { RunLinkTest(job); return; }
            job.State = "Scanning";
            List<string> dirs = new List<string>();
            List<SendFile> files = new List<SendFile>();
            Scan(job, dirs, files);
            long total = 0;
            foreach (SendFile f in files) total += f.Size;
            job.TotalBytes = total;
            job.Files = files.Count;
            // large files first, the biggest leading (the PS5's writers get going on them);
            // the small ones follow in folder order and travel in bundles
            files.Sort(delegate(SendFile a, SendFile b)
            {
                bool smallA = a.Size <= Proto.BundleFileMax, smallB = b.Size <= Proto.BundleFileMax;
                if (smallA != smallB) return smallA ? 1 : -1;
                if (!smallA && a.Size != b.Size) return b.Size.CompareTo(a.Size);
                return string.CompareOrdinal(a.Remote, b.Remote);
            });

            List<Route> all;
            lock (Gate) all = new List<Route>(Routes);
            if (all.Count == 0) throw new IOException("not connected to a PS5: press Connect first");
            Links.Check(all);
            List<Route> routes = Links.Choose(all, EthernetToo, WifiToo);
            if (routes.Count == 0)
                throw new IOException("no link to the PS5's receiver answers: press Connect (the receiver may need injecting)");
            SendCapMb = InFlightCapMb;
            if (!job.RemoteDir.StartsWith("/mnt/") && InternalDriveMb > 0)       // 0.34: the internal drive is the limit
            {
                int before = routes.Count;
                routes = Links.ForDrive(routes, InternalDriveMb);
                SendCapMb = Math.Min(InFlightCapMb, InternalInFlightMb);
                double carried = 0;
                List<string> kept = new List<string>();
                foreach (Route r in routes) { carried += r.EstimateMb; kept.Add(r.Name); }
                Log(string.Format("the internal drive writes about {0} MB/s: {1} {2} it ({3:0} MB/s){4}; at most {5} MB on its way " +
                                  "(settings.ini: internal_drive_mb, internal_inflight_mb)", InternalDriveMb, string.Join(" and ", kept.ToArray()),
                                  kept.Count == 1 ? "alone carries" : "together carry", carried,
                                  routes.Count < before ? ", the other links sit this send out" : "", SendCapMb));
            }
            List<string> names = new List<string>();
            foreach (Route r in routes) names.Add(r.Name + " x" + r.Threads);
            job.LinksUsed = string.Join(", ", names.ToArray());
            Log(string.Format("sending {0} ({1} files, {2}) over {3}", job.Name, files.Count, Theme.Size(total), job.LinksUsed));
            WaitForTrash(job);
            // 0.37: room on the PS5 first (receiver with drive space v1; an older one: no check). What is needed:
            // a send, its size; an install streamed into app.pkg, or one moved onto Sony's staging file
            // (internal), the pkg's size; an M.2 install the standard way, twice (the pkg, then Sony's copy).
            warnedLowSpace = false;
            bool install = job.InstallTo == "m2" || job.InstallTo == "internal";
            bool streamable = StreamInstall && install && files.Count == 1 && files[0].Size > (1L << 20) && Installer.IsFihPkg(files[0].Local);
            string drive = job.InstallTo == "m2" ? "/mnt/ext1" : job.InstallTo == "internal" ? "/data" : job.RemoteDir;
            CheckSpace(drive, job.InstallTo == "m2" && !streamable ? 2 * total : total, job.Name,
                       !install ? "sending it" : job.InstallTo == "m2" && !streamable ? "the pkg and Sony's install of it" : "installing it");
            job.State = "Sending";
            if (streamable)
            {
                if (TryDirectStreamFih(job, dirs, files[0], routes)) return;
                if (job.InstallTo == "m2")       // the standard way after all: the pkg, then Sony's copy of it
                    CheckSpace(drive, 2 * total, job.Name, "the pkg and Sony's install of it (the fast install didn't start)");
            }
            WriteProfile(files, total);
            job.TransferStarted = DateTime.UtcNow;
            job.TransferBaseBytes = 0;
            new BondedSend(this, job, routes).Run(dirs, files, ReceiverVersion >= Proto.BundleVersion);
        }

        /// <summary>0.36: Direct-to-app.pkg streaming for PS5 native FIH pkgs (both M.2 and internal drive).
        /// Phase 1: send sparse head (1 MB) + tail (FIH/SC + app.si; 0.37: from the pkg's header, at least 256 MB) to staging.
        /// Phase 2: (if M.2) llink (nullfs mount); then dopen (BGFT -> DbgInstall -> pause -> open app.pkg O_DIRECT).
        /// Phase 3: stream PlayGo Chunk body (offset 65536..aligned end) over bonded USB lanes to /@dstream/<name>.
        /// Phase 4: dfin (write app.crc, fill app.pbm, resume, wait for installed).
        /// 0.37: with a receiver that has stream buffer v1 ("darm" answers 0), dopen runs on its own thread and the
        /// body streams at once: the PS5 holds it in memory while Sony sets the install up (3-6 s that went unsent).
        /// Returns true if streamed & installed; false to fall back to normal send + finst.</summary>
        bool TryDirectStreamFih(Job job, List<string> dirs, SendFile orig, List<Route> routes)
        {
            // 0.38: whatever way it ends without the install, the sparse staging pkg (and the M.2's note) doesn't stay
            // behind on the PS5; a fall back to the standard install keeps it (that send fills the same file).
            bool m2 = job.InstallTo == "m2";
            HugeSend = false;           // the head and tail aren't one huge file (the flag was the last send's)
            streamKeepStaging = false;
            PkgBegun(orig.Remote);      // 0.43: should this PC stop mid-install, the staging pkg is deleted at the next Connect
            Preparing = true;           // 0.46: the graph shows "Preparing" until the body streams in earnest
            try
            {
                bool done = DirectStreamFih(job, dirs, orig, routes);
                if (done) PkgFinished(orig.Remote);     // installed: its staging pkg is swept (or kept, stream_cleanup = 0)
                return done;            // false: the standard send of the same pkg follows, and is listed as any pkg
            }
            catch (Exception)
            {
                if (!streamKeepStaging) StreamSweep(orig.Remote, m2, "the install didn't finish");
                if (streamKeepStaging || !StreamCleanup) PkgFinished(orig.Remote);     // the install may be finishing: the receiver clears it
                throw;
            }
            finally { HugeSend = false; Preparing = false; }
        }

        bool streamKeepStaging;

        /// <summary>0.38: deletes a stream install's staging pkg on the PS5 (to the drive's trash) and, on the M.2, its
        /// .m2 note. Best effort: a receiver that has cleared them itself answers "not there".</summary>
        void StreamSweep(string stagingRemote, bool m2, string why)
        {
            if (!StreamCleanup) return;
            try
            {
                using (Svc svc = new Svc(Host))
                {
                    svc.SetTimeout(30000);
                    long files, bytes;
                    string message;
                    int pkg = svc.Delete(stagingRemote, out files, out bytes, out message);
                    if (m2) svc.Delete(stagingRemote + ".m2", out files, out bytes, out message);
                    if (pkg == 1 || pkg == 3) Log("direct stream: " + why + ": the staging pkg " + stagingRemote + " was deleted from the PS5");
                    else if (pkg == 0) Log("direct stream: the staging pkg " + stagingRemote + " couldn't be deleted: delete it on the PS5 side by hand");
                }
            }
            catch (Exception e) { Log("direct stream: the staging pkg " + stagingRemote + " wasn't cleared (" + e.Message + ")"); }
        }

        /// <summary>0.38: what Sony's installer's refusals seen so far mean.</summary>
        static string InstallerWhy(uint rc)
        {
            if (rc == 0x80f00100) return " (seen for a pkg name with spaces or brackets, and for a pkg it can't read)";
            if (rc == 0x80b21104) return " (seen when the drive it installs to hadn't room)";
            if (rc == 0x80b2150f) return " (a pkg path it doesn't take)";
            return "";
        }

        bool DirectStreamFih(Job job, List<string> dirs, SendFile orig, List<Route> routes)
        {
            bool m2 = job.InstallTo == "m2";
            string name = orig.Remote.Substring(orig.Remote.LastIndexOf('/') + 1);   // 0.37: the PS5's (safe) name
            string stagingRemote = orig.Remote;
            string internalPath = Installer.InternalDir + "/" + name;
            long fileSize = orig.Size;
            long headLen = 1L << 20;                                    // 1 MB FIH header
            long tailBytes = 256L << 20;                                // 256 MB covers FIH/SC tail + app.si (most pkgs)
            long tailStart = (fileSize - tailBytes) & ~65535L;
            long headerTail = Installer.FihTailOffset(orig.Local, fileSize);
            if (headerTail > 0 && headerTail < tailStart)
            {
                // 0.37: a tail and app.si together larger than 256 MB: the whole of them, from where the header says
                Log("direct stream: the pkg's FIH/SC tail and app.si come to " + Theme.Size(fileSize - headerTail) + ": sending all of it");
                tailStart = headerTail & ~65535L;
            }
            if (tailStart < headLen) tailStart = headLen;

            // 0.39: a fast install only with a receiver that reads back what it wrote (stream verify v1). An older
            // one could mark a piece installed that never reached the drive (2026-11-28: three games that
            // installed and then hung the PS5 when they were started).
            if (!StreamCanVerify())
            {
                Log("direct stream: this receiver can't check what a fast install writes to the drive (it needs stream verify v1): " +
                    "using the standard install");
                return false;
            }

            // 0.40: the verify level goes into the PS5's receiver.conf, which the receiver reads when the install begins
            if (!ApplyVerifyLevel())
            {
                Log("direct stream: the verify level couldn't be set on the PS5, so what it would check isn't known: using the standard install");
                return false;
            }

            Log("direct stream: PS5 FIH pkg detected (" + name + ", " + Theme.Size(fileSize) + ", " +
                (m2 ? "M.2" : "internal") + "): sending sparse head+tail");

            // Phase 1: send sparse head + tail to staging file
            SendFile headSlice = new SendFile
            {
                Local = orig.Local, Remote = stagingRemote, Ext = ".pkg",
                StartOffset = 0, EndOffset = headLen,
                Size = headLen, Left = headLen, ReportTotal = fileSize
            };
            SendFile tailSlice = new SendFile
            {
                Local = orig.Local, Remote = stagingRemote, Ext = ".pkg",
                StartOffset = tailStart, EndOffset = fileSize,
                Size = fileSize - tailStart, Left = fileSize - tailStart, ReportTotal = fileSize
            };
            long sparseBytes = headSlice.Size + tailSlice.Size;
            // 0.39: the body ends exactly where the pkg's header says the FIH/SC tail begins, so no chunk reaches across
            // into the tail (receiver 0.42's logs: 61-185 pieces refused just below the tail on every stream install,
            // the part of the last chunk that lay before it). The tail is Sony's; it was never the stream's to write.
            long streamEnd = headerTail > 65536L && headerTail < fileSize ? headerTail : fileSize & ~65535L;
            long bodyBytes = streamEnd - 65536L;
            job.TotalBytes = sparseBytes + bodyBytes;

            int errorsBefore = job.Errors;
            new BondedSend(this, job, routes).Run(dirs, new List<SendFile> { headSlice, tailSlice }, false);
            // 0.38: a piece this PC couldn't read is skipped by a send; an install can't be built on that
            if (job.Errors != errorsBefore)
                throw new IOException("this PC couldn't read all of " + orig.Local + " (the log line above says why): nothing was installed");

            // Phase 2: (M.2 only) llink (nullfs mount); 0.37: darm; then dopen (install + pause + open app.pkg O_DIRECT)
            // 0.46: a receiver that flips the install location takes the target on dopen; it reads the pkg's
            // Title ID and flips 0x02880200 (PS4) / 0x02880300 (PS5) to internal=1 / m2=2, verifies, then opens app.pkg.
            string locSuffix = InstallLocFlip ? "\t" + (m2 ? "m2" : "internal") : "";
            uint a = 0, b = 0;
            DirectOpen open = null;
            try
            {
                using (Svc svc = new Svc(Host))
                {
                    svc.SetTimeout(120000);
                    if (m2)
                    {
                        int linked = svc.Drive("llink", stagingRemote + "\t" + internalPath, out a, out b);
                        if (linked != 0)
                        {
                            Log("direct stream: llink failed (" + Svc.Why(linked) + "): falling back to standard install");
                            job.TotalBytes = fileSize; job.DoneBytes = 0; job.SentBytes = 0;
                            return false;
                        }
                    }
                    int armed = svc.Drive("darm", internalPath, out a, out b);
                    if (armed == 0)
                    {
                        open = new DirectOpen(Host, internalPath + locSuffix, delegate
                        {
                            job.TransferBaseBytes = Interlocked.Read(ref job.DoneBytes);
                            job.TransferStarted = DateTime.UtcNow;
                            Preparing = false;
                        });
                        open.Start();
                        Log("direct stream: the PS5 holds what comes while it sets up the install: streaming now");
                    }
                    else
                    {
                        Log("direct stream: this receiver can't hold data before the install is set up (darm: " + armed +
                            "): streaming after it, as before");
                        int derr = svc.Drive("dopen", internalPath + locSuffix, out a, out b);
                        if (derr == 0 && a != 0) throw new StreamRefused(a);
                        if (derr != 0 || a != 0 || b != 0)
                        {
                            Log(string.Format("direct stream: dopen refused (err={0}, inst=0x{1:x8}, open={2}): falling back to standard install",
                                              derr, a, b));
                            job.TotalBytes = fileSize; job.DoneBytes = 0; job.SentBytes = 0;
                            return false;
                        }
                        Log("direct stream: app.pkg open on PS5 (O_DIRECT)");
                    }
                }
            }
            catch (StreamRefused) { throw; }
            catch (Exception e)
            {
                Log("direct stream: dopen failed (" + e.Message + "): falling back to standard install");
                if (open != null) open.Wait();
                job.TotalBytes = fileSize; job.DoneBytes = 0; job.SentBytes = 0;
                return false;
            }

            if (open == null)
            {
                job.TransferBaseBytes = Interlocked.Read(ref job.DoneBytes);
                job.TransferStarted = DateTime.UtcNow;
                Preparing = false;   // when dopen runs in the background, DirectOpen clears Preparing once app.pkg is open
            }
            Log("direct stream: streaming " + Theme.Size(bodyBytes) + " over " + job.LinksUsed);

            // Phase 3: stream PlayGo Chunk body directly into /@dstream/<name> over all bonded USB lanes
            SendFile bodySlice = new SendFile
            {
                Local = orig.Local,
                Remote = "/@dstream/" + name,
                Ext = ".pkg",
                StartOffset = 65536L,
                EndOffset = streamEnd,
                Size = bodyBytes,
                Left = bodyBytes,
                ReportTotal = fileSize,
                NoBackHelp = true,              // 0.38: tail is FIH/SC — receiver skips it, don't waste USB bandwidth
                MinChunkBytes = 8 * 1024 * 1024, // 0.38: 8 MB minimum chunk — internal T2 showed 16 MB/s at 64KB vs 197 at 16MB
                ChunkBytes = StreamPieceMb << 20 // 0.41: and the same size on every link (StreamPieceMb)
            };
            if (StreamInFlightMb > 0 && StreamInFlightMb < SendCapMb)
            {
                SendCapMb = StreamInFlightMb;   // 0.41 (this send's cap; the next send sets its own)
                Log("direct stream: " + StreamPieceMb + " MB pieces on every link, at most " + SendCapMb + " MB on its way unanswered " +
                    "(settings.ini: stream_piece_mb, stream_inflight_mb)");
            }
            if (!AppReceiver && SendCapMb > 176)
                SendCapMb = 176;   // 0.57: stay under Payload ELF's 192 MB DSB buffer on direct-stream PKGs only
            HugeSend = true;
            try
            {
                new BondedSend(this, job, routes).Run(new List<string>(), new List<SendFile> { bodySlice }, false);
                if (job.Errors != errorsBefore)
                    throw new IOException("this PC couldn't read all of " + orig.Local + " (the log line above says why): the install was given up");
            }
            catch (Exception)
            {
                if (open != null)
                {
                    open.Wait();
                    if (!open.Ok && open.InstallerRc != 0) throw new StreamRefused(open.InstallerRc);
                    if (!open.Ok && !job.Cancel.IsCancellationRequested && job.Errors == errorsBefore)
                    {
                        // 0.37: the PS5 refused the chunks because the install couldn't be set up (DirectOpen aborted it)
                        Log("direct stream: " + open.Message + ": falling back to standard install");
                        job.TotalBytes = fileSize; job.DoneBytes = 0; job.SentBytes = 0;
                        return false;
                    }
                }
                try
                {
                    using (Svc svc = new Svc(Host)) { svc.SetTimeout(30000); svc.Drive("dabort", "0", out a, out b); }
                }
                catch (Exception) { }
                throw;
            }
            if (open != null)
            {
                open.Wait();
                Log("direct stream: " + open.Message);
                if (!open.Ok && open.InstallerRc != 0) throw new StreamRefused(open.InstallerRc);
                if (!open.Ok)
                {
                    Log("direct stream: falling back to standard install");
                    job.TotalBytes = fileSize; job.DoneBytes = 0; job.SentBytes = 0;
                    return false;
                }
            }

            // Phase 3b (0.39): the PS5 reads back every piece it wrote; what is missing or wrong is sent again
            StreamVerify(job, routes, orig, name, 65536L, headerTail > 0 ? headerTail : 0L, streamEnd, errorsBefore);

            // Phase 4: dfin — the PS5 checks once more, then app.crc, app.pbm, resume, wait for Sony (~2s)
            Log("direct stream: every piece checked, finalizing install on PS5 (dfin)");
            int ferr;
            try
            {
                using (Svc svc = new Svc(Host))
                {
                    svc.SetTimeout(300000);         // 0.37: it may still be writing what it holds (a slow drive)
                    ferr = svc.Drive("dfin", "0", out a, out b);
                }
            }
            catch (Exception e)
            {
                // 0.38: every byte landed and the PS5 was asked to finish, then it stopped answering (2026-11-27: receiver
                // 0.41 stopped in its own clean-up after "installed in 318 s"). The install may well be done: nothing
                // is deleted, and the job says what to look at instead of a bare socket error.
                streamKeepStaging = true;
                throw new IOException("the PS5 stopped answering while it finished the install (" + e.Message + "). All of the pkg " +
                                      "had landed, so the install may be complete: look for " + name + " on the PS5's home screen " +
                                      "before sending it again. /data/prospero-sender/playgo-report.txt on the PS5 has what it did.");
            }
            if (ferr != 0)
                throw new IOException("the PS5 couldn't finish the install (dfin: " + Svc.Why(ferr) + "): nothing was marked installed");
            job.StreamInstalled = true;
            job.InstallTo = null;
            Log("direct stream: " + name + " installed directly to " + (m2 ? "M.2" : "internal drive") + "!");
            StreamSweep(stagingRemote, m2, "installed");
            return true;
        }

        /// <summary>0.39: whether the receiver has "dverify" (stream verify v1). With no stream open it answers 9
        /// (EBADF); a receiver without it answers 1, 22 or 45.</summary>
        bool StreamCanVerify()
        {
            try
            {
                using (Svc svc = new Svc(Host))
                {
                    svc.SetTimeout(15000);
                    uint a, b;
                    int rc = svc.Drive("dverify", "0:0", out a, out b);
                    return rc == 9 || rc == 0;
                }
            }
            catch (Exception) { return false; }
        }

        /// <summary>0.40: writes VerifyLevel into /data/prospero-sender/receiver.conf on the PS5 as dstream_verify_live and
        /// dstream_verify_pct (receiver app 0.54+ reads them when an install begins). Every other line of the file is
        /// kept as it is. Nothing is written when the file already says the same, or when it has neither key and the
        /// level is Full (the receiver's default). False: the file couldn't be read or written.</summary>
        bool ApplyVerifyLevel()
        {
            const string conf = "/data/prospero-sender/receiver.conf";
            int level = VerifyLevel < 0 || VerifyLevel >= VerifyNames.Length ? 0 : VerifyLevel;
            string live = VerifyLive[level].ToString(), pct = VerifyPct[level].ToString();
            try
            {
                using (Svc svc = new Svc(Host))
                {
                    svc.SetTimeout(15000);
                    bool there = false;
                    foreach (RemoteEntry entry in svc.ListOne("/data/prospero-sender"))
                        if (entry.Name == "receiver.conf") there = true;
                    byte[] had = there ? svc.Read(conf, 0) : new byte[0];
                    if (had == null)
                    {
                        Log("verify level: " + conf + " is on the PS5 but couldn't be read");
                        return false;
                    }
                    List<string> lines = new List<string>();
                    string hadLive = null, hadPct = null;
                    foreach (string line in Encoding.UTF8.GetString(had).Replace("\r", "").Split('\n'))
                    {
                        int eq = line.IndexOf('=');
                        string key = (eq < 0 ? line : line.Substring(0, eq)).Trim();
                        string value = eq < 0 ? "" : line.Substring(eq + 1).Trim();
                        if (key == "dstream_verify_live") { hadLive = value; continue; }
                        if (key == "dstream_verify_pct") { hadPct = value; continue; }
                        lines.Add(line);
                    }
                    while (lines.Count > 0 && lines[lines.Count - 1].Trim().Length == 0) lines.RemoveAt(lines.Count - 1);
                    if ((hadLive == live && hadPct == pct) || (hadLive == null && hadPct == null && level == 0))
                    {
                        Log("verify level: " + VerifyNames[level]);
                        return true;
                    }
                    lines.Add("dstream_verify_live = " + live);
                    lines.Add("dstream_verify_pct = " + pct);
                    if (!svc.Write(conf, Encoding.UTF8.GetBytes(string.Join("\n", lines.ToArray()) + "\n")))
                    {
                        Log("verify level: the PS5 didn't take the new " + conf);
                        return false;
                    }
                    Log("verify level: " + VerifyNames[level] + " (written to the PS5's receiver.conf; it needs receiver app 0.54 or newer, " +
                        "an older one reads everything back)");
                    return true;
                }
            }
            catch (Exception ex)
            {
                Log("verify level: " + ex.Message);
                return false;
            }
        }

        const int VerifyRounds = 5;     // tries at sending again what didn't read back right

        void StreamAbort()
        {
            try
            {
                uint a, b;
                using (Svc svc = new Svc(Host)) { svc.SetTimeout(30000); svc.Drive("dabort", "0", out a, out b); }
            }
            catch (Exception) { }
        }

        /// <summary>0.39 (stream verify v1): the PS5 reads back from its drive every piece the stream wrote in bytes
        /// [from, to) (to 0: up to where its body ends) and lists what is missing or doesn't match what was sent. Those
        /// ranges are sent again over the links and checked again, up to VerifyRounds times. Returns when all of it
        /// is right; otherwise the stream is aborted and the job fails: nothing is marked installed on a guess.</summary>
        void StreamVerify(Job job, List<Route> routes, SendFile orig, string name, long from, long to, long streamEnd, int errorsBefore)
        {
            Log("direct stream: all of it is sent; the PS5 is reading back what it wrote to the drive");
            DateTime began = DateTime.UtcNow;
            long resent = 0;
            for (int round = 1; ; round++)
            {
                List<long[]> ranges = new List<long[]>();
                uint bad = 0;
                int verr;
                try
                {
                    using (Svc svc = new Svc(Host))
                    {
                        svc.SetTimeout(3600000);        // it reads the whole body back: minutes on a big pkg
                        verr = svc.Verify(from, to, ranges, out bad);
                    }
                }
                catch (Exception e)
                {
                    StreamAbort();
                    throw new IOException("the PS5 stopped answering while it checked what it wrote (" + e.Message +
                                          "): nothing was marked installed");
                }
                if (verr != 0)
                {
                    StreamAbort();
                    throw new IOException("the PS5 couldn't check what it wrote (dverify: " + Svc.Why(verr) +
                                          "): nothing was marked installed");
                }
                if (bad == 0)
                {
                    double secs = (DateTime.UtcNow - began).TotalSeconds;
                    Log("direct stream: every piece is on the PS5's drive and reads back as it was sent (" +
                        secs.ToString("0") + " s" + (resent > 0 ? ", " + Theme.Size(resent) + " sent again over " + (round - 1) + " rounds" : "") + ")");
                    return;
                }
                long bytes = 0;
                foreach (long[] r in ranges)
                {
                    if (r[0] < 65536L || r[1] <= 0 || (r[0] & 65535L) != 0 || (r[1] & 65535L) != 0 || r[0] + r[1] > streamEnd)
                    {
                        StreamAbort();
                        throw new IOException("the PS5's list of what to send again makes no sense (bytes " + r[0] + " + " + r[1] +
                                              "): nothing was marked installed");
                    }
                    bytes += r[1];
                }
                if (round > VerifyRounds || ranges.Count == 0)
                {
                    StreamAbort();
                    throw new IOException(bad + " pieces of the pkg still aren't right on the PS5's drive after " + (round - 1) +
                                          " tries at sending them again" + (ranges.Count > 0 ? " (the first at byte " + ranges[0][0] + ")" : "") +
                                          ": nothing was marked installed. /data/prospero-sender/playgo-report.txt on the PS5 lists them; " +
                                          "if it is the same place every time, that part of the drive may be failing.");
                }
                Log("direct stream: " + bad + " pieces aren't right on the PS5's drive (" + Theme.Size(bytes) + " in " + ranges.Count +
                    " ranges, the first at byte " + ranges[0][0] + "): sending them again (try " + round + " of " + VerifyRounds + ")");
                if (round > 1) Thread.Sleep(2000 * (round - 1));     // refused again: give Sony's side a moment longer each time

                List<SendFile> again = new List<SendFile>();
                foreach (long[] r in ranges)
                    again.Add(new SendFile
                    {
                        Local = orig.Local, Remote = "/@dstream/" + name, Ext = ".pkg",
                        StartOffset = r[0], EndOffset = r[0] + r[1],
                        Size = r[1], Left = r[1], ReportTotal = orig.Size,
                        NoBackHelp = true,
                        ChunkBytes = StreamPieceMb << 20       // 0.41: as the body
                    });
                job.TotalBytes += bytes;
                resent += bytes;
                try
                {
                    new BondedSend(this, job, routes).Run(new List<string>(), again, false);
                    if (job.Errors != errorsBefore)
                        throw new IOException("this PC couldn't read all of " + orig.Local + " (the log line above says why): the install was given up");
                }
                catch (Exception)
                {
                    StreamAbort();
                    throw;
                }
            }
        }

        /// <summary>0.38: Sony's installer itself refused the pkg. The standard install asks the same installer the
        /// same thing after copying the whole pkg (2026-11-27: 221 GB copied, then refused again), so it isn't tried.</summary>
        class StreamRefused : IOException
        {
            public StreamRefused(uint rc)
                : base(string.Format("Sony's installer refused this pkg (0x{0:x8}){1}: nothing more was sent", rc, InstallerWhy(rc))) { }
        }

        /// <summary>0.37: "dopen" on its own connection and thread, while the body streams (the receiver holds the
        /// chunks until app.pkg is open). If it fails, "dabort" follows at once, so the PS5 refuses the chunks
        /// still coming and the send stops instead of filling the PS5's memory.</summary>
        class DirectOpen
        {
            readonly string host, path;
            readonly Action onDone;
            readonly ManualResetEvent done = new ManualResetEvent(false);
            readonly Stopwatch took = new Stopwatch();
            public volatile bool Ok;
            public volatile string Message = "dopen: no answer";
            public volatile uint InstallerRc;     // 0.38: Sony's installer's own answer when it refused (else 0)

            public DirectOpen(string host, string path, Action onDone)
            {
                this.host = host;
                this.path = path;
                this.onDone = onDone;
            }

            public void Start()
            {
                Thread t = new Thread(Run);
                t.IsBackground = true;
                t.Name = "dopen";
                took.Start();
                t.Start();
            }

            void Run()
            {
                try
                {
                    uint a, b;
                    int derr;
                    using (Svc svc = new Svc(host))
                    {
                        svc.SetTimeout(120000);
                        derr = svc.Drive("dopen", path, out a, out b);
                    }
                    Ok = derr == 0 && a == 0 && b == 0;
                    if (derr == 0) InstallerRc = a;
                    Message = Ok ? string.Format("app.pkg opened on the PS5 {0:0.0} s after the stream began", took.Elapsed.TotalSeconds)
                                 : string.Format("dopen refused (err={0}, inst=0x{1:x8}, open={2})", derr, a, b);
                }
                catch (Exception e)
                {
                    Ok = false;
                    Message = "dopen failed (" + e.Message + ")";
                }
                if (!Ok)
                {
                    try
                    {
                        uint a, b;
                        using (Svc svc = new Svc(host)) { svc.SetTimeout(30000); svc.Drive("dabort", "0", out a, out b); }
                    }
                    catch (Exception) { }
                }
                if (onDone != null) onDone();
                done.Set();
            }

            public void Wait() { done.WaitOne(130000); }
        }

        /// <summary>The trash folder of the drive a PS5 path is on (where the receiver puts what it
        /// deletes, and empties in the background); null for a path on neither kind of drive.</summary>
        static string TrashFor(string remoteDir)
        {
            if (remoteDir.StartsWith("/mnt/"))
            {
                int slash = remoteDir.IndexOf('/', 5);
                return (slash < 0 ? remoteDir : remoteDir.Substring(0, slash)) + "/.pw-trash";
            }
            if (remoteDir == "/data" || remoteDir.StartsWith("/data/")) return "/data/.pw-trash";
            return null;
        }

        /// <summary>Holds a send while the PS5 is still clearing files deleted from the drive it goes
        /// to. A send started into that stalls on every link at once (2026-11-21: 45 s of 20-460 MB/s
        /// after a 104 GB delete, then 1,100), and the receiver makes new large files wait for the
        /// deleted ones' blocks anyway. Two minutes at most.</summary>
        void WaitForTrash(Job job)
        {
            string trash = TrashFor(job.RemoteDir);
            if (trash == null || ReceiverVersion < 67) return;
            DateTime until = DateTime.UtcNow.AddSeconds(120), moved = DateTime.UtcNow;
            bool said = false;
            int before = -1;
            while (DateTime.UtcNow < until)
            {
                job.Cancel.Token.ThrowIfCancellationRequested();
                int left = 0;
                try
                {
                    using (Svc svc = new Svc(Host))
                    {
                        List<RemoteEntry> inside;
                        if (svc.ListMany(new string[] { trash }).TryGetValue(trash, out inside) && inside != null) left = inside.Count;
                    }
                }
                catch (Exception)
                {
                    return;                               // the service port doesn't answer: nothing to wait on
                }
                if (left == 0)
                {
                    if (said) Log("the PS5 has finished clearing deleted files");
                    return;
                }
                if (!said)
                {
                    said = true;
                    job.State = "Preparing";
                    Log("waiting for the PS5 to finish clearing deleted files (" + left + " in its trash) before sending");
                }
                if (left != before)
                {
                    before = left;
                    moved = DateTime.UtcNow;
                }
                else if ((DateTime.UtcNow - moved).TotalSeconds > 45)
                {
                    Log("the PS5's trash hasn't changed for 45 s (" + left + " left in it): sending anyway");
                    return;
                }
                Thread.Sleep(1000);
            }
            Log("the PS5 is still clearing deleted files after 2 minutes: sending anyway");
        }

        /// <summary>The receiver's settings for this send, as Turbo's profiles set them (6.25), into
        /// receiver-profile.conf: a folder of files is written one writer a file, front to back
        /// (a piece waits up to 50 ms for the one before it); one huge file takes four writers
        /// with no waiting, since every fast link then works on it at once.</summary>
        void WriteProfile(List<SendFile> files, long total)
        {
            long biggest = 0;
            foreach (SendFile f in files) biggest = Math.Max(biggest, f.Size);
            bool huge = biggest >= (4L << 30) && biggest >= 0.5 * total;
            HugeSend = huge;
            if (ReceiverVersion < 82) return;
            string name = huge ? "one huge file" : "a folder of files";
            string keys = huge && AppReceiver && AppHugeWriters == 1 ? "file_writers = 1\nin_order_ms = 0\nshare_fd = 1\n"
                        : huge ? "file_writers = " + Math.Max(1, Math.Min(16, AppReceiver ? AppHugeWriters : HugeWriters)) + "\nin_order_ms = 0\nshare_fd = 0\n" : "file_writers = 1\nin_order_ms = 50\nshare_fd = 1\n";
            // 0.22: the app reads as many pieces ahead per connection as this program sends ahead
            keys += "pump_queue = " + (AppReceiver ? Math.Max(8, Math.Min(32, Links.AppAhead)) : 8) + "\n";
            string text = "# " + Proto.AppName + " " + Proto.Version + "'s profile for this send: " + name + "\n" +
                          "# written at each send's start; a key in receiver.conf wins over these\n" + keys +
                          // 0.32: the send's size, for Prospero Receiver App 0.12's picture (the towers' inner light, the
                          // starburst when the send is whole). The receiver itself doesn't read it.
                          "send_bytes = " + total + "\n";
            try
            {
                using (Svc svc = new Svc(Host))
                {
                    if (svc.Write("/data/prospero-sender/receiver-profile.conf", Encoding.UTF8.GetBytes(text)))
                        Log("profile: " + name + " (" + keys.Trim().Replace("\n", ", ") + ")");
                    else Log("profile: the receiver didn't take receiver-profile.conf");
                }
            }
            catch (Exception e)
            {
                Log("profile: receiver-profile.conf not written (" + e.Message + ")");
            }
        }

        /// <summary>Whether a piece of this file is worth trying LZ4 on.</summary>
        public bool LzWorth(SendFile f)
        {
            if (!Lz4On) return false;
            if (f == null) return true;                   // a bundle of small files
            if (f.LzHit) return true;
            if (f.LzMiss >= 2) return false;
            // 0.42: looked up in a copy that is never changed once it is made, so no lock is taken here. Before, every
            // connection took LzSkipExt's lock before every piece, and LzResult wrote its log line while holding it.
            HashSet<string> skip = lzSkipNow;
            if (skip == null)
            {
                lock (LzSkipExt)
                {
                    skip = new HashSet<string>(LzSkipExt, StringComparer.OrdinalIgnoreCase);
                    lzSkipNow = skip;
                }
            }
            return !skip.Contains(f.Ext ?? "");
        }

        /// <summary>0.42: an extension LZ4 is never tried on (settings.ini: lz4skip).</summary>
        public void LzSkipAdd(string ext)
        {
            lock (LzSkipExt)
            {
                if (LzSkipExt.Add(ext)) lzSkipNow = null;
            }
        }

        /// <summary>What a try did: a file whose first two pieces didn't shrink isn't tried again,
        /// and an extension whose first three files all went that way is skipped from then on.</summary>
        public void LzResult(SendFile f, bool shrank)
        {
            if (f == null) return;
            if (shrank) { f.LzHit = true; }
            else if (!f.LzHit && Interlocked.Increment(ref f.LzMiss) != 2) return;
            else if (f.LzHit) return;
            string ext = f.Ext ?? "";
            if (ext.Length == 0) return;
            string say = null;
            lock (LzSkipExt)
            {
                int[] counts;
                if (!lzExt.TryGetValue(ext, out counts))
                {
                    counts = new int[2];
                    lzExt[ext] = counts;
                }
                if (shrank) counts[1]++; else counts[0]++;
                if (counts[1] == 0 && counts[0] >= 3 && LzSkipExt.Add(ext))
                {
                    lzSkipNow = null;
                    say = "LZ4: " + ext + " files don't shrink: they go as they are from now on";
                }
            }
            if (say != null) Log(say);      // 0.42: said once the lock is let go
        }
    }

    /// <summary>Every 5 seconds of a send, one log line that says where the time goes: the whole
    /// send's speed, how fast the PC read, how the large files stand, and for each link its speed, its
    /// pieces, how long a piece took to go onto the wire and how long the PS5 took to answer
    /// it. The answer is the PS5 writing the piece, so it is the PS5's side of the story.</summary>
    class Traffic
    {
        readonly List<Route> routes;
        readonly long[] bytes, pieces, send, answer;
        long last, lastRead, lastReadTicks, lastReadCount;
        public const double EverySeconds = 5.0;

        public Traffic(List<Route> routes)
        {
            this.routes = routes;
            int n = routes.Count;
            bytes = new long[n]; pieces = new long[n]; send = new long[n]; answer = new long[n];
            last = Stopwatch.GetTimestamp();
            Take();
        }

        void Take()
        {
            for (int i = 0; i < routes.Count; i++)
            {
                LinkStat s = routes[i].Stat;
                bytes[i] = Interlocked.Read(ref s.Bytes);
                pieces[i] = Interlocked.Read(ref s.Pieces);
                send[i] = Interlocked.Read(ref s.SendTicks);
                answer[i] = Interlocked.Read(ref s.AnswerTicks);
            }
        }

        /// <summary>The line when 5 s have passed since the last one, else null.</summary>
        public string Line(string standing, long readSoFar) { return Line(standing, readSoFar, 0, 0); }

        /// <summary>0.41: with what the PC's drive took for a large file's piece, when given.</summary>
        public string Line(string standing, long readSoFar, long readTicks, long readCount)
        {
            long now = Stopwatch.GetTimestamp();
            double seconds = (now - last) / (double)Stopwatch.Frequency;
            if (seconds < EverySeconds) return null;
            long[] b0 = (long[])bytes.Clone(), p0 = (long[])pieces.Clone(), s0 = (long[])send.Clone(), a0 = (long[])answer.Clone();
            Take();
            double total = 0;
            List<string> parts = new List<string>();
            double ms = 1000.0 / Stopwatch.Frequency;
            for (int i = 0; i < routes.Count; i++)
            {
                long count = pieces[i] - p0[i];
                double rate = (bytes[i] - b0[i]) / 1048576.0 / seconds;
                total += rate;
                parts.Add(string.Format("{0} x{1}: {2:0} MB/s, {3} pieces, wire {4:0} ms, PS5 answer {5:0} ms",
                    routes[i].Name, routes[i].Threads, rate, count,
                    count > 0 ? (send[i] - s0[i]) * ms / count : 0, count > 0 ? (answer[i] - a0[i]) * ms / count : 0));
            }
            double read = (readSoFar - lastRead) / 1048576.0 / seconds;
            long pieceCount = readCount - lastReadCount;
            string readEach = pieceCount > 0 ? string.Format(" ({0:0} ms a piece)", (readTicks - lastReadTicks) * ms / pieceCount) : "";
            last = now;
            lastRead = readSoFar;
            lastReadTicks = readTicks;
            lastReadCount = readCount;
            return string.Format("traffic: {0:0} MB/s landed, {1:0} MB/s read{2}, {3} | ", total, read, readEach, standing) + string.Join(" | ", parts.ToArray());
        }
    }

    /// <summary>One connection to the receiver: TCP on a network link, or the USB bridge cable.
    /// Send puts one packet (its header, then size bytes of data) on it and waits for the
    /// receiver's answer: true when the PS5 did what was asked.</summary>
    abstract class Channel
    {
        public long SendTicks, AnswerTicks;       // the last Send: on the wire, then waiting for the answer
        /// <summary>Puts one packet on the connection without waiting for its answer (0.12: a fast
        /// link keeps a second piece on its way while the PS5 writes the first). The token goes to
        /// Collect; answers come back in the order the packets were posted.</summary>
        public abstract object Post(byte[] head, byte[] data, int size);
        public abstract bool Collect(object token);
        /// <summary>0.24: whether the oldest posted packet's answer is here already (Collect won't wait).</summary>
        public abstract bool Ready(object token);
        public bool Send(byte[] head, byte[] data, int size) { return Collect(Post(head, data, size)); }
        public abstract void Close();

        public static Channel Open(Route route)
        {
            if (route.Usb) return new UsbChannel(route.UsbIndex);
            return new TcpChannel(Proto.Connect(route.Local, route.Remote, route.Port, Proto.ConnectTimeoutMs));
        }
    }

    class TcpChannel : Channel
    {
        readonly Socket socket;
        public TcpChannel(Socket socket) { this.socket = socket; }

        public override object Post(byte[] head, byte[] data, int size)
        {
            long began = Stopwatch.GetTimestamp();
            Proto.SendAll(socket, head, head.Length);
            if (size > 0) Proto.SendAll(socket, data, size);
            long sent = Stopwatch.GetTimestamp();
            SendTicks = sent - began;
            return sent;
        }

        public override bool Collect(object token)
        {
            bool ok = Proto.Answer(socket);
            AnswerTicks = Stopwatch.GetTimestamp() - (long)token;
            return ok;
        }

        public override bool Ready(object token)
        {
            try { return socket.Poll(0, SelectMode.SelectRead); }      // an answer byte, or the connection ended: Collect finds out which
            catch (Exception) { return true; }
        }

        public override void Close() { Proto.Close(socket); }
    }

    /// <summary>The cable is opened once and shared by every connection on its route, so closing
    /// one of them leaves it open.</summary>
    class UsbChannel : Channel
    {
        readonly UsbPipe pipe;
        public UsbChannel(int index) { pipe = UsbPipe.Ping(index); }
        public override object Post(byte[] head, byte[] data, int size)
        {
            return pipe.Post(head, data, size, out SendTicks);
        }

        public override bool Collect(object token)
        {
            return pipe.Collect(token, 0, out AnswerTicks);
        }

        public override bool Ready(object token) { return pipe.Ready(token); }
        public override void Close() { }
    }

    /// <summary>A large file on its way: the part not yet handed out is [Front, Back). The link that
    /// owns it takes pieces from the front, in order; a link that helps takes them from the back.</summary>
    class FileRun
    {
        public SendFile File;
        public Route Owner;
        public long Front, Back;
        public int Users;               // connections working on it now
        public int Helpers;             // ... of them helping from its end
        public bool Empty, EmptySent;   // a zero-length file: one empty piece makes it on the PS5
        public readonly object ReadGate = new object();   // 0.38: held to take and read a piece of a file on a hard disk
        public bool OneSaid;
        public bool Failed;             // the PC could not read it: the rest is skipped
        public bool Started;            // a connection has begun it (files begin one after another, not all at once)
        public bool HelpSaid;           // its first helper was logged
        public readonly object Gate = new object();

        public long Left
        {
            get { lock (Gate) return Failed ? 0 : Empty ? (EmptySent ? 0 : 1) : Back - Front; }
        }
    }

    /// <summary>One job's send over the chosen links.
    ///
    /// Files are given to links by size (0.8), as Turbo does it:
    ///   - Large files belong to the fast links (the Realtek 2.5 / 5 / 10 GbE lanes and the USB
    ///     bridge cable). Each connection owns one large file and sends its pieces in order, so the
    ///     PS5 writes that file from start to end with one writer instead of many links scattering
    ///     pieces into it. The largest files go to the fastest link first.
    ///   - Small files travel in bundles, and the slow links (the PS5's own Ethernet, Wi-Fi, an
    ///     AX88179) take those. A slow link takes a large file, the smallest one left, only when
    ///     no small file is waiting.
    ///   - A fast link with no file of its own left helps the file with the most still to go, taking
    ///     pieces from its end, so the send never waits on one slow link's last file.</summary>
    class BondedSend
    {
        readonly Engine eng;
        readonly Job job;
        readonly List<Route> routes;
        readonly CancellationToken cancel;
        readonly ConcurrentQueue<Piece> again = new ConcurrentQueue<Piece>();        // pieces to send again, any link
        readonly ConcurrentQueue<Piece> againBig = new ConcurrentQueue<Piece>();     // ... larger than a slow link should carry
        readonly Dictionary<int, ConcurrentBag<byte[]>> pools = new Dictionary<int, ConcurrentBag<byte[]>>();
        int poolKeep = 8, fastConnected;
        readonly object pick = new object();              // guards the two lists below, runs and every run's Users
        // 0.10: the files that carry the bytes (MainMin and up) go first and on their own. Every new
        // file costs the PS5 an open (reserving its blocks, or renaming and trimming a spare), and a
        // burst of opens stalls its drive: 0.8 opened some 100 files in the first 15 s of a send and
        // crawled until they were made. So main files begin one every MainGap, and the mid-size and
        // small files wait until the main ones are all on their way (Turbo 6.41 found the same with
        // many small files: made alongside the large ones they held the M.2 to 125-330 MB/s).
        const long MainMin = 32L * 1024 * 1024;
        static readonly long MainGap = TimeSpan.TicksPerMillisecond * 250, MidGap = TimeSpan.TicksPerMillisecond * 30;
        // 0.23: Prospero Receiver App holds what arrives in game memory while the PS5 opens files, so the
        // large files begin 50 ms apart and every link is full within about a second.
        // 0.24: no gap at all. 0.23's 50 ms put the 23rd large file 1.1 s after the first (and each mid-size
        // file's start pushed the next large one back): about 1.5 GB of the first five seconds went unsent.
        static readonly long AppMainGap = 0;
        List<SendFile> big = new List<SendFile>();        // main files, the largest first; [bigHead, bigTail] not yet given out
        int bigHead, bigTail = -1;
        List<SendFile> mid = new List<SendFile>();        // too large for a bundle, smaller than MainMin; the same way
        int midHead, midTail = -1;
        volatile bool tailOpen;                           // the main files are all on their way: mid-size files and bundles go now
        long lastStart;                                   // ticks: when a file last began
        readonly List<FileRun> runs = new List<FileRun>();
        BlockingCollection<Piece> small;                  // bundles of small files, read ahead
        List<SendFile> smallFiles = new List<SendFile>();
        readonly object bundleGate = new object();
        List<SendFile> bundleFiles = new List<SendFile>();
        List<byte[]> bundleData = new List<byte[]>();
        int bundleBytes;
        int nextSmall, readersLeft, outstanding, connected;
        long readBytes;                                   // read from the PC's drives so far
        public long ReadTicks, ReadCount;                 // 0.41: Stopwatch ticks spent reading large files' pieces, and how many pieces
        public double SteadySeconds;                      // 0.41: from 2 s into the send to its end ...
        public long SteadyBytes;                          // ... and what landed in that time (the start's ramp left out)
        volatile bool stop, smallDone;
        volatile string fatal;
        long lastUp;                                      // ticks: when a connection last was up
        long began;                                       // ticks: when the send started

        class Conn
        {
            public byte[] Scratch, Check, Tried;
            public int[] Table;
            public FileRun Run;                           // the large file this connection works on
            public bool Helping;                          // ... from its end, as a helper
            public FileStream Stream;
            public FileRun StreamRun;
        }

        public BondedSend(Engine eng, Job job, List<Route> routes)
        {
            this.eng = eng;
            this.job = job;
            this.routes = routes;
            cancel = job.Cancel.Token;
        }

        public void Run(List<string> dirs, List<SendFile> files, bool bundles)
        {
            MakeFolders(dirs);
            if (files.Count == 0) return;
            foreach (SendFile f in files)
            {
                f.Track = Engine.TracksPkg(f);           // 0.43
                if (bundles && f.ReportTotal == 0 && f.Size <= Proto.BundleFileMax) smallFiles.Add(f);
                else if (f.Size >= MainMin) big.Add(f);
                else mid.Add(f);
            }
            Comparison<SendFile> largestFirst = delegate(SendFile a, SendFile b)
            {
                return a.Size != b.Size ? b.Size.CompareTo(a.Size) : string.CompareOrdinal(a.Remote, b.Remote);
            };
            big.Sort(largestFirst);
            mid.Sort(largestFirst);
            bigTail = big.Count - 1;
            midTail = mid.Count - 1;
            tailOpen = big.Count == 0;
            small = new BlockingCollection<Piece>(6);
            began = DateTime.UtcNow.Ticks;
            int threads = 0;
            foreach (Route r in routes)
            {
                threads += r.Threads;
                if (!pools.ContainsKey(r.PieceBytes)) pools[r.PieceBytes] = new ConcurrentBag<byte[]>();
            }
            // 0.38: ensure pool for MinChunkBytes overrides (/@dstream/ uses 8 MB minimum)
            foreach (SendFile f in files)
            {
                if (f.MinChunkBytes > 0 && !pools.ContainsKey(f.MinChunkBytes))
                    pools[f.MinChunkBytes] = new ConcurrentBag<byte[]>();
                if (f.ChunkBytes > 0 && !pools.ContainsKey(f.ChunkBytes))        // 0.41
                    pools[f.ChunkBytes] = new ConcurrentBag<byte[]>();
            }
            poolKeep = Math.Max(8, threads);
            lastUp = DateTime.UtcNow.Ticks;

            // the largest files to the fastest links before anything starts
            List<Route> fast = new List<Route>();
            foreach (Route r in routes) if (r.Fast) fast.Add(r);
            fast.Sort(delegate(Route a, Route b) { return b.EstimateMb.CompareTo(a.EstimateMb); });
            lock (pick)
            {
                foreach (Route r in fast)
                    for (int i = 0; i < Math.Min(r.BigSlots, r.Threads) && bigHead <= bigTail; i++) NewRun(r, true, false);
            }

            List<Thread> running = new List<Thread>();
            int readers = smallFiles.Count == 0 ? 0 : Math.Min(4, smallFiles.Count);
            readersLeft = readers;
            if (readers == 0) smallDone = true;
            for (int i = 0; i < readers; i++)
            {
                Thread t = new Thread(SmallReader);
                t.IsBackground = true;
                t.Name = "small files";
                running.Add(t);
                t.Start();
            }
            foreach (Route r in routes)
            {
                for (int i = 0; i < r.Threads; i++)
                {
                    Route route = r;
                    Thread t = new Thread(delegate() { Connection(route); });
                    t.IsBackground = true;
                    t.Name = "link " + r.Name;
                    running.Add(t);
                    t.Start();
                }
            }
            Traffic traffic = new Traffic(routes);
            Stopwatch sendClock = Stopwatch.StartNew();
            double steadyAt = -1;
            long steadyFrom = 0;
            while (fatal == null && !cancel.IsCancellationRequested)
            {
                if (steadyAt < 0 && sendClock.Elapsed.TotalSeconds >= 2.0)
                {
                    steadyAt = sendClock.Elapsed.TotalSeconds;
                    steadyFrom = Interlocked.Read(ref job.DoneBytes);
                }
                if (AllDone()) break;
                if (!tailOpen && eng.AppReceiver && eng.AppSmallFirst)
                {
                    // 0.23: nothing is left for the end, where the fast links had only crumbs to carry
                    tailOpen = true;
                    if (mid.Count + smallFiles.Count > 0)
                        eng.Log("Receiver App: " + mid.Count + " mid-size and " + smallFiles.Count + " small files go from the start, on the slower links, alongside the large ones");
                }
                if (!tailOpen && MainGivenOut())
                {
                    tailOpen = true;
                    if (mid.Count + smallFiles.Count > 0)
                        eng.Log("the large files are all on their way: " + mid.Count + " mid-size and " + smallFiles.Count + " small files go now");
                }
                string line = traffic.Line(Where(), Interlocked.Read(ref readBytes), Interlocked.Read(ref ReadTicks), Interlocked.Read(ref ReadCount));
                if (line != null) eng.Log(line);
                if (Thread.VolatileRead(ref connected) > 0) lastUp = DateTime.UtcNow.Ticks;
                else if (DateTime.UtcNow.Ticks - lastUp > TimeSpan.TicksPerSecond * 60)
                    fatal = "no link to the PS5 has answered for a minute";
                Thread.Sleep(50);
            }
            if (steadyAt >= 0)
            {
                SteadySeconds = sendClock.Elapsed.TotalSeconds - steadyAt;
                SteadyBytes = Interlocked.Read(ref job.DoneBytes) - steadyFrom;
            }
            stop = true;
            try { small.CompleteAdding(); } catch (Exception) { }
            foreach (Thread t in running) t.Join(3000);
            if (cancel.IsCancellationRequested) throw new OperationCanceledException();
            if (fatal != null) throw new IOException(fatal);
        }

        /// <summary>Nothing is left to hand out and every piece handed out has landed.</summary>
        bool AllDone()
        {
            if (!tailOpen || !smallDone || small.Count > 0) return false;
            lock (pick)
            {
                if (bigHead <= bigTail || midHead <= midTail) return false;
                foreach (FileRun run in runs)
                    if (run.Left > 0) return false;
            }
            return Thread.VolatileRead(ref outstanding) == 0;
        }

        /// <summary>Every main file has been given out to its last piece.</summary>
        bool MainGivenOut()
        {
            lock (pick)
            {
                if (bigHead <= bigTail) return false;
                foreach (FileRun run in runs)
                    if (run.Left > 0) return false;
            }
            return true;
        }

        /// <summary>For the traffic line: how the large files stand.</summary>
        string Where()
        {
            int open = 0, waiting, later;
            lock (pick)
            {
                waiting = bigTail - bigHead + 1;
                later = midTail - midHead + 1;
                foreach (FileRun run in runs)
                    if (run.Left > 0 && run.Started) open++;
            }
            return string.Format("{0} large files open, {1} waiting, {2} mid-size later, {3} bundles ready", open, Math.Max(0, waiting), Math.Max(0, later), small.Count);
        }

        /// <summary>Folders first, over one connection, the shallow ones leading.</summary>
        void MakeFolders(List<string> dirs)
        {
            if (dirs.Count == 0) return;
            dirs.Sort(delegate(string a, string b)
            {
                int da = a.Split('/').Length, db = b.Split('/').Length;
                return da != db ? da.CompareTo(db) : string.CompareOrdinal(a, b);
            });
            Exception last = null;
            foreach (Route r in routes)
            {
                Channel s = null;
                string refused = null;
                try
                {
                    s = Channel.Open(r);
                    foreach (string dir in dirs)
                    {
                        cancel.ThrowIfCancellationRequested();
                        byte[] p = Proto.Packet(Proto.OpMkdir, false, 0, 0, 0, 0, Encoding.UTF8.GetBytes(dir));
                        if (!s.Send(p, null, 0)) { refused = dir; break; }
                    }
                    if (refused == null) return;
                }
                catch (OperationCanceledException) { throw; }
                catch (SocketException e) { last = e; }
                catch (IOException e) { last = e; }          // the link dropped: the next one is tried
                finally { if (s != null) s.Close(); }
                if (refused != null) throw new IOException("the PS5 could not make the folder " + refused);
            }
            throw new IOException("the folders could not be made on the PS5: " + (last != null ? last.Message : "no link"));
        }

        byte[] Rent(int size)
        {
            byte[] b;
            return pools[size].TryTake(out b) ? b : new byte[size];
        }

        void Return(byte[] buffer)
        {
            ConcurrentBag<byte[]> pool;
            if (pools.TryGetValue(buffer.Length, out pool) && pool.Count < poolKeep) pool.Add(buffer);
        }

        /// <summary>A piece that has to go again: a large one waits for a fast link (on Wi-Fi it could
        /// take longer than the answer is waited for) unless no fast link is up.</summary>
        void Again(Piece piece)
        {
            if (piece.Posted)           // 0.25: it goes again, so it is no longer on its way
            {
                piece.Posted = false;
                Interlocked.Add(ref job.SentBytes, -piece.Credit);
            }
            if (piece.Len > Proto.ChunkSize) againBig.Enqueue(piece); else again.Enqueue(piece);
        }

        bool TakeAgain(Route route, out Piece piece)
        {
            if ((route.Fast || Thread.VolatileRead(ref fastConnected) == 0) && againBig.TryDequeue(out piece)) return true;
            return again.TryDequeue(out piece);
        }

        // ---------------------------------------------------------------- small files: bundles

        void PushSmall(Piece p)
        {
            Interlocked.Increment(ref outstanding);
            try
            {
                small.Add(p, cancel);
            }
            catch (Exception)
            {
                Interlocked.Decrement(ref outstanding);
                throw;
            }
        }

        void SmallReader()
        {
            try
            {
                while (!stop)
                {
                    int i = Interlocked.Increment(ref nextSmall) - 1;
                    if (i >= smallFiles.Count) break;
                    SendFile f = smallFiles[i];
                    try
                    {
                        ReadSmall(f);
                    }
                    catch (OperationCanceledException) { return; }
                    catch (InvalidOperationException) { return; }             // the queue closed: the send is over
                    catch (Exception e)
                    {
                        Interlocked.Increment(ref job.Errors);
                        Interlocked.Add(ref job.TotalBytes, -f.Size);         // what never left the PC no longer counts
                        eng.Log("skipped " + f.Local + ": " + e.Message);
                    }
                }
            }
            finally
            {
                if (Interlocked.Decrement(ref readersLeft) == 0)
                {
                    try
                    {
                        Piece ready;
                        lock (bundleGate) ready = TakeBundle();
                        if (ready != null) PushSmall(ready);
                    }
                    catch (Exception) { }
                    smallDone = true;
                }
            }
        }

        void ReadSmall(SendFile f)
        {
            byte[] data = File.ReadAllBytes(f.Local);
            if (data.Length != f.Size)
            {
                Interlocked.Add(ref job.TotalBytes, data.Length - f.Size);
                f.Size = data.Length;
                f.Left = data.Length;
            }
            Interlocked.Add(ref readBytes, data.Length);
            if (data.Length > Proto.BundleFileMax)
            {
                // it grew past the bundle limit since the scan: plain pieces
                for (long offset = 0; offset < data.Length; offset += Proto.ChunkSize)
                {
                    int n = (int)Math.Min(Proto.ChunkSize, data.Length - offset);
                    Piece p = new Piece();
                    p.Op = Proto.OpFileChunk;
                    p.PathText = f.Remote;
                    p.Path = Encoding.UTF8.GetBytes(f.Remote);
                    p.Data = new byte[n];
                    Buffer.BlockCopy(data, (int)offset, p.Data, 0, n);
                    p.Len = n;
                    p.Offset = offset;
                    p.Total = data.Length;
                    p.Credit = n;
                    p.File = f;
                    PushSmall(p);
                }
                return;
            }
            byte[] path = Encoding.UTF8.GetBytes(f.Remote);
            if (path.Length == 0 || path.Length >= 1024) throw new IOException("the path is too long for the receiver");
            byte[] entry = new byte[6 + path.Length + data.Length];
            entry[0] = (byte)path.Length;
            entry[1] = (byte)(path.Length >> 8);
            Proto.Put32(entry, 2, (uint)data.Length);
            Buffer.BlockCopy(path, 0, entry, 6, path.Length);
            Buffer.BlockCopy(data, 0, entry, 6 + path.Length, data.Length);
            Piece ready = null;
            lock (bundleGate)
            {
                bundleFiles.Add(f);
                bundleData.Add(entry);
                bundleBytes += entry.Length;
                if (bundleBytes >= Proto.BundleBytes || bundleFiles.Count >= Proto.BundleFiles) ready = TakeBundle();
            }
            if (ready != null) PushSmall(ready);
        }

        /// <summary>The waiting small files as one OP_BUNDLE piece: entries [u16 path length]
        /// [u32 size][path][data]. Called with bundleGate held.</summary>
        Piece TakeBundle()
        {
            if (bundleFiles.Count == 0) return null;
            byte[] data = new byte[bundleBytes];
            int at = 0;
            long credit = 0;
            foreach (byte[] entry in bundleData)
            {
                Buffer.BlockCopy(entry, 0, data, at, entry.Length);
                at += entry.Length;
            }
            foreach (SendFile f in bundleFiles) credit += f.Size;
            Piece p = new Piece();
            p.Op = Proto.OpBundle;
            p.PathText = bundleFiles[0].Remote;
            p.Path = Encoding.UTF8.GetBytes(p.PathText);
            p.Data = data;
            p.Len = data.Length;
            p.Credit = credit;
            p.Members = bundleFiles.Count;
            bundleFiles = new List<SendFile>();
            bundleData = new List<byte[]>();
            bundleBytes = 0;
            return p;
        }

        // ---------------------------------------------------------------- large files: who sends which

        /// <summary>The next large file not yet given out becomes route's: the largest, or for a slow
        /// link the smallest. Called with pick held.</summary>
        FileRun NewRun(Route route, bool largest, bool fromMid)
        {
            SendFile f = fromMid ? (largest ? mid[midHead++] : mid[midTail--]) : (largest ? big[bigHead++] : big[bigTail--]);
            FileRun run = new FileRun();
            run.File = f;
            run.Owner = route;
            run.Front = f.StartOffset;
            run.Back = f.EndOffset > 0 ? f.EndOffset : f.Size;
            run.Empty = run.Back <= run.Front;
            runs.Add(run);
            return run;
        }

        /// <summary>Whether a file may begin now: one every MainGap (MidGap for the mid-size ones), so
        /// the PS5 opens them one after another. Called with pick held.</summary>
        bool MayStart(bool midSize)
        {
            long now = DateTime.UtcNow.Ticks;
            if (now - lastStart < (midSize ? MidGap : eng.AppReceiver ? AppMainGap : MainGap)) return false;
            lastStart = now;
            return true;
        }

        /// <summary>A large file for a connection of route to work on from the front: one the route
        /// owns already (the one with the fewest connections on it) once it owns as many as it
        /// sends at once, else a new one. null: there is none.</summary>
        FileRun Own(Route route, bool largest)
        {
            lock (pick)
            {
                FileRun mine = null, fresh = null;
                int owned = 0;
                foreach (FileRun run in runs)
                {
                    if (run.Owner != route || run.Left <= 0) continue;
                    owned++;
                    if (!run.Started)
                    {
                        if (fresh == null) fresh = run;             // given out before the start, not begun
                    }
                    else if (mine == null || run.Users < mine.Users) mine = run;
                }
                // a new file, when one may begin now: one given out before the start, else the next waiting
                bool mainLeft = bigHead <= bigTail, midLeft = tailOpen && midHead <= midTail;
                if (fresh != null || ((mainLeft || midLeft) && owned < route.BigSlots))
                {
                    // 0.23: with the app a slower link begins the mid-size files first, while the fast links carry the large ones
                    bool midSize = fresh == null && (!mainLeft || (midLeft && eng.AppReceiver && eng.AppSmallFirst && !route.Fast));
                    if (MayStart(midSize))
                    {
                        if (fresh == null) fresh = NewRun(route, largest, midSize);
                        fresh.Started = true;
                        fresh.Users++;
                        return fresh;
                    }
                    // its turn to begin a file comes within the gap: it waits for that rather than join a
                    // file already begun, where it would stay until that file is done
                    return null;
                }
                // a file whose link has no connection up any more (or never had one) is taken over
                if (DateTime.UtcNow.Ticks - began > TimeSpan.TicksPerSecond * 3)
                {
                    foreach (FileRun run in runs)
                    {
                        if (run.Users != 0 || run.Owner == route || run.Left <= 0) continue;
                        if (Thread.VolatileRead(ref run.Owner.Stat.Connections) != 0) continue;
                        run.Owner = route;
                        run.Started = true;
                        run.Users = 1;
                        return run;
                    }
                }
                if (mine != null) mine.Users++;
                return mine;
            }
        }

        /// <summary>The large file with the most still to go, for a fast link with nothing of its own
        /// left: it takes pieces from the file's end. null: nothing is worth helping.</summary>
        // 0.23: with the app the last files take more helpers, each with pieces ahead: what one writer
        // can't take at once waits in game memory, not in the system pool that stalled.
        const int AppHelpUsers = 8, AppHelpAhead = 4;
        const int HelpUsers = 2;       // helper connections one file takes at most (its owner's are its own)

        FileRun Help()
        {
            lock (pick)
            {
                // while main files still wait to begin, a connection waits for its own instead
                if (bigHead <= bigTail) return null;
                foreach (FileRun run in runs)
                    if (!run.Started && run.Left > 0) return null;
                FileRun most = null;
                long mostLeft = 2L * Proto.ChunkSize - 1;         // less than two pieces: its owner finishes it
                foreach (FileRun run in runs)
                {
                    long left = run.Left;
                    // 0.15: a file that already has HelpUsers helpers takes no more. The PS5 writes a file
                    // with one writer, so a whole link's connections on one file (0.14: 12 of them, each
                    // with pieces ahead) only queued their pieces in the receiver's RAM until the kernel
                    // stalled it (2026-11-21 05:12, three "FMEM allocation timeout"s as the helping began).
                    // 0.17: not for one huge file. There every link has to join it (0.16 sent a 7.4 GB iso over
                    // the 5 GbE lane and two cable connections only), and the receiver takes 4 writers on it.
                    if (run.Empty || left <= mostLeft || run.Helpers >= (eng.HugeSend ? 1000 : eng.AppReceiver ? AppHelpUsers : HelpUsers)) continue;
                    if (run.File.NoBackHelp) continue;  // 0.38: /@dstream/ files: tail is FIH/SC, back-helping wastes bandwidth
                    most = run;
                    mostLeft = left;
                }
                if (most != null)
                {
                    most.Users++;
                    most.Helpers++;
                }
                return most;
            }
        }

        /// <summary>0.38: a begun file that takes no helpers from its end (NoBackHelp) and still has pieces to hand
        /// out, for another fast link's connection to work on from the front. null: there is none.</summary>
        FileRun JoinFront()
        {
            lock (pick)
            {
                foreach (FileRun run in runs)
                {
                    if (!run.File.NoBackHelp || !run.Started || run.Empty || run.Left <= 0) continue;
                    run.Users++;
                    return run;
                }
            }
            return null;
        }

        void Release(Conn c)
        {
            if (c.Run == null) return;
            lock (pick)
            {
                c.Run.Users--;
                if (c.Helping) c.Run.Helpers--;
            }
            c.Run = null;
            c.Helping = false;
        }

        /// <summary>The next piece of c's file, read from the PC: from the front, or for a helper
        /// from the back. null: the file has nothing left to hand out.</summary>
        Piece Claim(Conn c, int chunk)
        {
            // 0.38: from a hard disk, one piece is taken and read at a time, so the disk reads the file front to
            // back; many connections reading at their own offsets at once made its head jump between them.
            FileRun run = c.Run;
            bool one = eng.SourceRead == 1 || (eng.SourceRead == 0 && !run.Empty && SourceDrive.SeekPenalty(run.File.Local));
            if (!one) return ClaimNow(c, chunk);
            lock (run.ReadGate)
            {
                if (!run.OneSaid)
                {
                    run.OneSaid = true;
                    if (eng.SourceRead == 0)
                        eng.Log(FileName(run.File.Remote) + " is on a hard disk: this PC reads it one piece at a time, front to back (settings.ini: source_read = 2 reads as from an SSD)");
                }
                return ClaimNow(c, chunk);
            }
        }

        Piece ClaimNow(Conn c, int chunk)
        {
            FileRun run = c.Run;
            SendFile f = run.File;
            long offset;
            int length;
            lock (run.Gate)
            {
                if (run.Failed) return null;
                if (run.Empty)
                {
                    if (run.EmptySent) return null;
                    run.EmptySent = true;
                    offset = 0;
                    length = 0;
                }
                else
                {
                    long left = run.Back - run.Front;
                    if (left <= 0) return null;
                    if (!c.Helping)
                    {
                        offset = run.Front;
                        length = (int)Math.Min(chunk, left);
                        run.Front += length;
                    }
                    else
                    {
                        offset = (run.Back - 1) / chunk * chunk;
                        if (offset < run.Front) offset = run.Front;
                        length = (int)(run.Back - offset);
                        run.Back = offset;
                    }
                }
                Interlocked.Increment(ref outstanding);
            }
            byte[] buffer = length > 0 ? Rent(chunk) : new byte[0];
            try
            {
                if (length > 0)
                {
                    if (c.StreamRun != run)
                    {
                        if (c.Stream != null) c.Stream.Dispose();
                        c.Stream = null;
                        c.StreamRun = null;
                        c.Stream = new FileStream(f.Local, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1 << 16, FileOptions.SequentialScan);
                        c.StreamRun = run;
                    }
                    long readBegan = Stopwatch.GetTimestamp();
                    if (c.Stream.Position != offset) c.Stream.Seek(offset, SeekOrigin.Begin);
                    int got = 0;
                    while (got < length)
                    {
                        int n = c.Stream.Read(buffer, got, length - got);
                        if (n <= 0) throw new IOException("the file is shorter than it was when the send started");
                        got += n;
                    }
                    Interlocked.Add(ref readBytes, length);
                    Interlocked.Add(ref ReadTicks, Stopwatch.GetTimestamp() - readBegan);     // 0.41: how long this PC's drive took
                    Interlocked.Increment(ref ReadCount);
                }
            }
            catch (Exception e)
            {
                // unreadable: this piece and all that was not handed out yet are skipped
                long rest;
                bool first;
                lock (run.Gate)
                {
                    rest = run.Back - run.Front;
                    run.Front = run.Back;
                    first = !run.Failed;
                    run.Failed = true;
                }
                if (length > 0) Return(buffer);
                Interlocked.Add(ref job.TotalBytes, -(rest + length));
                Interlocked.Decrement(ref outstanding);
                if (first)
                {
                    Interlocked.Increment(ref job.Errors);
                    eng.Log("skipped " + f.Local + ": " + e.Message);
                }
                return null;
            }
            Piece p = new Piece();
            p.Op = Proto.OpFileChunk;
            p.PathText = f.Remote;
            p.Path = Encoding.UTF8.GetBytes(f.Remote);
            p.Data = buffer;
            p.Len = length;
            p.Offset = offset;
            p.Total = f.ReportTotal > 0 ? f.ReportTotal : f.Size;
            p.Credit = length;
            p.File = f;
            p.Pooled = length > 0;
            return p;
        }

        /// <summary>What a connection of route sends next; null when there is nothing for it now.</summary>
        int sitOutSaid;

        Piece Next(Route route, Conn c)
        {
            // 0.18: one huge file goes over the fast links only (the Realtek lanes on USB 3 and the USB
            // bridge cable); the others sit it out while a fast link is up. 2026-11-21, the same
            // 23.86 GB file: all six links 474 MB/s on average (80-718), without the USB 2.0 adapter and
            // the home network 760 (885-890 after a slow start), the three fast links alone 892 (903-940).
            if (eng.HugeSend && !route.Fast && Thread.VolatileRead(ref fastConnected) > 0)
            {
                if (Interlocked.Exchange(ref sitOutSaid, 1) == 0)
                    eng.Log("one huge file: the fast links carry it; the 1 Gbit/s links and the home network sit this send out");
                return null;
            }
            for (int round = 0; round < 4; round++)
            {
                if (c.Run != null)
                {
                    // 0.41: a file with ChunkBytes goes in pieces of that size on every link
                    int chunk = c.Run.File.ChunkBytes > 0 ? c.Run.File.ChunkBytes
                              : c.Run.File.MinChunkBytes > route.PieceBytes ? c.Run.File.MinChunkBytes : route.PieceBytes;
                    Piece p = Claim(c, chunk);
                    if (p != null) return p;
                    Release(c);
                }
                Piece bundle;
                if (route.Fast)
                {
                    c.Run = Own(route, true);
                    if (c.Run != null) continue;
                    if (tailOpen && small.TryTake(out bundle)) return bundle;
                }
                else
                {
                    // a slow link: once the main files are on their way, the small files in bundles; before
                    // that (and after them) a file of its own, the smallest one left
                    if (tailOpen && small.TryTake(out bundle, smallDone ? 0 : 50)) return bundle;
                    c.Run = Own(route, false);
                    if (c.Run != null) continue;
                }
                // 0.38: a /@dstream/ body (NoBackHelp) has no helpers from its end, which left every link but its
                // owner's with nothing to do: a second lane carried nothing of a stream install. Its other fast
                // links join it from the front instead, as its owner's connections do (the PS5 writes each piece
                // at its own offset; the end is the FIH/SC tail, which must not go first).
                if (route.Fast)
                {
                    c.Run = JoinFront();
                    if (c.Run != null)
                    {
                        if (!c.Run.HelpSaid)
                        {
                            c.Run.HelpSaid = true;
                            eng.Log(route.Name + " joins " + FileName(c.Run.File.Remote) + " from the front, alongside " + c.Run.Owner.Name);
                        }
                        continue;
                    }
                }
                c.Run = Help();
                c.Helping = c.Run != null;
                if (c.Run == null) return null;
                if (!c.Run.HelpSaid)
                {
                    c.Run.HelpSaid = true;
                    eng.Log(route.Name + " has no file of its own left and helps " + FileName(c.Run.File.Remote) + " from its end (" + Theme.Size(c.Run.Left) + " to go)");
                }
            }
            return null;
        }

        static string FileName(string remote)
        {
            int slash = remote.LastIndexOf('/');
            return slash >= 0 ? remote.Substring(slash + 1) : remote;
        }

        // ---------------------------------------------------------------- connections

        long inFlight;                 // bytes posted and not answered yet, every link together

        bool OverCap(int more)
        {
            long now = Interlocked.Read(ref inFlight);
            return now > 0 && now + more > (long)eng.SendCapMb * 1024 * 1024;
        }

        void Connection(Route route)
        {
            Conn state = new Conn();
            Channel s = null;
            Piece piece = null;
            Queue<Piece> flying = new Queue<Piece>();     // posted, not answered yet (oldest first)
            Queue<object> tokens = new Queue<object>();
            int ahead = Math.Max(1, route.Ahead);
            int failures = 0;
            bool said = false;
            while (!stop)
            {
                try
                {
                    if (s == null)
                    {
                        s = Channel.Open(route);
                        Interlocked.Increment(ref connected);
                        if (route.Fast) Interlocked.Increment(ref fastConnected);
                        Interlocked.Increment(ref route.Stat.Connections);
                        if (said) eng.Log(route.Name + " is back and joins the send");
                        failures = 0;
                        said = false;
                    }
                    int helpAhead = Math.Min(ahead, AppHelpAhead);
                    int limit = state.Helping ? helpAhead : ahead;      // a helper waits for each answer
                    // 0.24: an answer that is here already is taken before another piece is posted. 0.23 posted
                    // 32 pieces before it read the first answer, so pieces the PS5 had written long before
                    // still counted as on their way: the graph ran up to 10 s late and showed bursts.
                    bool answered = flying.Count > 0 && s.Ready(tokens.Peek());
                    if (!answered && !eng.Paused && flying.Count < limit)
                    {
                        if (piece == null && !TakeAgain(route, out piece)) piece = Next(route, state);
                        // 0.17: the cap on what all links keep unanswered. Over it, a connection with a piece
                        // on its way waits for that answer first; one with none waits for room.
                        if (piece != null && flying.Count == 0)
                            while (OverCap(piece.Len) && !stop) Thread.Sleep(2);
                        if (piece != null && !(flying.Count > 0 && OverCap(piece.Len)))
                        {
                            Interlocked.Add(ref inFlight, piece.Len);
                            flying.Enqueue(piece);
                            Piece posted = piece;
                            piece = null;
                            tokens.Enqueue(PostPiece(s, route, posted, state));
                            if (flying.Count < (state.Helping ? helpAhead : ahead)) continue;       // one more on its way before waiting
                        }
                    }
                    if (flying.Count == 0)
                    {
                        Thread.Sleep(20);
                        continue;
                    }
                    Piece done = flying.Peek();
                    bool ok = CollectPiece(s, route, done, tokens.Peek());
                    flying.Dequeue();
                    tokens.Dequeue();
                    Interlocked.Add(ref inFlight, -done.Len);
                    if (ok)
                    {
                        // a large file's first piece is the PS5 opening it: how long that took, for the log
                        if (done.File != null && done.Offset == 0 && done.Total >= 256L * 1024 * 1024)
                            eng.Log(string.Format("opened {0} ({1}) on {2}: the PS5 answered its first piece in {3:0} ms",
                                                  FileName(done.PathText), Theme.Size(done.Total), route.Name, s.AnswerTicks * 1000.0 / Stopwatch.Frequency));
                        Landed(route, done);
                    }
                    else if (++done.Fails >= 3)
                    {
                        fatal = "the PS5 could not write " + done.PathText + " (is the drive full, or the folder read-only?)";
                    }
                    else
                    {
                        Again(done);
                    }
                }
                catch (Exception e)
                {
                    if (s != null)
                    {
                        s.Close();
                        s = null;
                        Interlocked.Decrement(ref connected);
                        if (route.Fast) Interlocked.Decrement(ref fastConnected);
                        Interlocked.Decrement(ref route.Stat.Connections);
                    }
                    if (piece != null)
                    {
                        Again(piece);                     // another connection takes it
                        piece = null;
                    }
                    while (flying.Count > 0)                  // posted but never answered
                    {
                        Piece lost = flying.Dequeue();
                        Interlocked.Add(ref inFlight, -lost.Len);
                        Again(lost);
                    }
                    tokens.Clear();
                    Release(state);                       // its file goes on with the other connections
                    if (stop) break;
                    if (!(e is SocketException) && !(e is IOException) && !(e is ObjectDisposedException))
                    {
                        fatal = e.GetType().Name + ": " + e.Message;
                        break;
                    }
                    failures++;
                    if (failures == 3 && !said)
                    {
                        said = true;
                        eng.Log(route.Name + " isn't answering (" + e.Message + "): its files go over the other links; trying again every 10 s");
                    }
                    for (int i = 0; i < (failures < 3 ? 10 : 100) && !stop; i++) Thread.Sleep(100);
                }
            }
            Release(state);
            if (state.Stream != null)
            {
                try { state.Stream.Dispose(); } catch (Exception) { }
            }
            if (s != null)
            {
                s.Close();
                Interlocked.Decrement(ref connected);
                if (route.Fast) Interlocked.Decrement(ref fastConnected);
                Interlocked.Decrement(ref route.Stat.Connections);
            }
        }

        object PostPiece(Channel s, Route route, Piece piece, Conn c)
        {
            SendFile file = piece.File;                  // 0.43: a pkg is listed as unfinished before its first piece goes
            if (file != null && file.Track && Interlocked.Exchange(ref file.Begun, 1) == 0) eng.PkgBegun(file.Remote);
            byte[] data = piece.Data;
            int size = piece.Len;
            bool packed = false;
            if (piece.Len > 0 && eng.LzWorth(piece.File))
            {
                int n = TryLz4(piece, c);
                if (n > 0)
                {
                    data = c.Scratch;
                    size = n;
                    packed = true;
                }
            }
            byte[] head = Proto.Packet(piece.Op, packed, piece.Offset, piece.Total, size, piece.Len, piece.Path);
            piece.WireBytes = head.Length + size;
            object token = s.Post(head, data, size);
            Interlocked.Add(ref route.Stat.SendTicks, s.SendTicks);
            Interlocked.Add(ref route.Stat.Sent, piece.Credit);
            Interlocked.Add(ref job.SentBytes, piece.Credit);
            piece.Posted = true;
            return token;
        }

        bool CollectPiece(Channel s, Route route, Piece piece, object token)
        {
            bool ok = s.Collect(token);
            Interlocked.Add(ref route.Stat.AnswerTicks, s.AnswerTicks);
            Interlocked.Increment(ref route.Stat.Pieces);
            if (ok) Interlocked.Add(ref route.Stat.Wire, piece.WireBytes);
            return ok;
        }

        const int Sample = 64 * 1024;

        /// <summary>The piece as an LZ4 block in c.Scratch when that makes it smaller: its size, else 0.
        /// A large piece is tried on a 64 KB sample first. Every packed piece is unpacked again and
        /// compared before it is sent, so a compressor fault can never reach the PS5.</summary>
        int TryLz4(Piece piece, Conn c)
        {
            int len = piece.Len;
            if (c.Table == null) c.Table = Lz4.NewTable();
            if (len >= 4 * Sample)
            {
                if (c.Tried == null) c.Tried = new byte[Lz4.MaxCompressed(Sample)];
                int sample = Lz4.Compress(piece.Data, Sample, c.Tried, c.Table);
                if (sample > 0.97 * Sample)
                {
                    eng.LzResult(piece.File, false);
                    return 0;
                }
            }
            int need = Lz4.MaxCompressed(len);
            if (c.Scratch == null || c.Scratch.Length < need) c.Scratch = new byte[need];
            int n = Lz4.Compress(piece.Data, len, c.Scratch, c.Table);
            if (n >= len)
            {
                eng.LzResult(piece.File, false);
                return 0;
            }
            if (c.Check == null || c.Check.Length < len) c.Check = new byte[len];
            bool same = Lz4.Decompress(c.Scratch, n, c.Check, len);
            for (int i = 0; same && i < len; i++)
                if (c.Check[i] != piece.Data[i]) same = false;
            if (!same)
            {
                eng.Lz4On = false;
                eng.Log("LZ4 self-check failed on " + piece.PathText + ": compression is off, the piece goes as it is");
                return 0;
            }
            eng.LzResult(piece.File, n <= 0.97 * len);
            return n;
        }

        void Landed(Route route, Piece piece)
        {
            Interlocked.Add(ref route.Stat.Bytes, piece.Credit);
            Interlocked.Add(ref job.DoneBytes, piece.Credit);
            if (piece.File == null) Interlocked.Add(ref job.FilesDone, piece.Members);
            else if (Interlocked.Add(ref piece.File.Left, -piece.Credit) <= 0)
            {
                Interlocked.Increment(ref job.FilesDone);
                if (piece.File.Track) eng.PkgFinished(piece.File.Remote);     // 0.43: all of it landed
            }
            if (piece.Pooled) Return(piece.Data);
            piece.Data = null;
            Interlocked.Decrement(ref outstanding);
        }
    }
}
