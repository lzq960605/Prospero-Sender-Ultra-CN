// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra: the window. This PC on the left, the PS5 on the right, the
// transfer queue and the per-link speed graph underneath.
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace PSUltra
{
    class Settings
    {
        readonly Dictionary<string, string> values = new Dictionary<string, string>();
        public static string Folder
        {
            get
            {
                string local = Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData);
                string folder = Path.Combine(local, "prospero-sender-ultra");
                // Settings saved by builds from before the rename stay in use.
                string older = Path.Combine(local, "prospero-sender-lite");
                if (!Directory.Exists(folder) && Directory.Exists(older)) return older;
                return folder;
            }
        }
        static string FilePath { get { return Path.Combine(Folder, "settings.ini"); } }

        public void Load()
        {
            try
            {
                foreach (string line in File.ReadAllLines(FilePath))
                {
                    int eq = line.IndexOf('=');
                    if (eq > 0) values[line.Substring(0, eq)] = line.Substring(eq + 1);
                }
            }
            catch (Exception) { }
        }

        public void Save()
        {
            try
            {
                Directory.CreateDirectory(Folder);
                List<string> lines = new List<string>();
                foreach (KeyValuePair<string, string> pair in values) lines.Add(pair.Key + "=" + pair.Value);
                lines.Sort(StringComparer.Ordinal);
                File.WriteAllLines(FilePath, lines.ToArray());
            }
            catch (Exception) { }
        }

        public string Get(string key, string fallback)
        {
            string v;
            return values.TryGetValue(key, out v) ? v : fallback;
        }

        public bool GetBool(string key, bool fallback) { return Get(key, fallback ? "1" : "0") == "1"; }
        public void Set(string key, string value) { values[key] = value; }
        public void SetBool(string key, bool value) { values[key] = value ? "1" : "0"; }
        public bool Has(string key) { return values.ContainsKey(key); }

        /// <summary>The log: logs\ultra-log.txt beside the exe (as Turbo keeps its own), or in the
        /// settings folder when that can't be written.</summary>
        public static string LogPath
        {
            get
            {
                try
                {
                    string folder = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "logs");
                    Directory.CreateDirectory(folder);
                    return Path.Combine(folder, "ultra-log.txt");
                }
                catch (Exception)
                {
                    try { Directory.CreateDirectory(Folder); } catch (Exception) { }
                    return Path.Combine(Folder, "ultra-log.txt");
                }
            }
        }
    }

    class Meter
    {
        public Series Line = new Series();
        readonly Queue<long[]> window = new Queue<long[]>();     // { timestamp, bytes }, the last second

        public float Push(long stamp, long bytes)
        {
            window.Enqueue(new long[] { stamp, bytes });
            while (window.Count > 5) window.Dequeue();
            long[] first = window.Peek();
            double seconds = (stamp - first[0]) / (double)Stopwatch.Frequency;
            if (bytes < first[1]) { Clear(); window.Enqueue(new long[] { stamp, bytes }); return 0; }
            if (seconds < 0.85) return 0;
            return (float)((bytes - first[1]) / 1048576.0 / seconds);
        }

        public void Clear()                   // 0.46: blank the meter (install prep: no dead air on the graph)
        {
            window.Clear();
            Line.Now = 0;
            Line.Peak = 0;
            Array.Clear(Line.Values, 0, Line.Values.Length);
        }
    }

    class MainForm : Form
    {
        readonly Engine eng = new Engine();
        readonly Settings settings = new Settings();
        readonly Dictionary<string, Meter> meters = new Dictionary<string, Meter>();
        // 0.25: the same links counted as the PC hands data to them. Both are kept every tick, so the
        // graph can be switched during a send without losing its history.
        readonly Dictionary<string, Meter> sentMeters = new Dictionary<string, Meter>();
        bool graphSent;
        float peakWritten, peakSent;
        readonly List<string> logLines = new List<string>();
        FilePane local, remote;
        ListView queueList, linkList;
        Label linkTotals;
        SpeedGraph graph;
        TextBox hostBox, loaderBox;
        Button connectButton, injectButton;
        Button safeButton;                 // 0.43: Safe Connect
        bool safeBusy;
        CheckBox autoBox, lz4Box, ethBox, wifiBox, netBox;
        Label status, logLine;
        SplitContainer mainSplit, browserSplit, lowerSplit;
        System.Windows.Forms.Timer tick, standby;
        string[] clip;
        string lastStatus = "";
        PayloadsForm payloads;
        ReceiverForm receiverForm;
        NotifyIcon tray;
        CheckBox notifyBox;
        Button pauseButton, cancelButton, cancelAllButton, ps5CancelButton;

        [System.Runtime.InteropServices.DllImport("user32.dll")]
        static extern bool FlashWindow(IntPtr hWnd, bool invert);
        int baseInFlightMb = 700, appInFlightMb = 10000, appAhead = 32;   // 0.22: see Connect
        bool clipCut;       // 0.21: the clipboard came from Cut: Paste moves
        bool clipRemote, connected, working, fillingLinks, placedSplits, searchingConnect, wasPreparing, avgSentMode;
        DateTime searchLinksUntil = DateTime.MinValue, nextSearchPoll = DateTime.MinValue, avgSince = DateTime.MinValue, nextHealthPoll = DateTime.MinValue;
        int healthPolling;
        Job avgJob;
        long avgBaseBytes;
        int connectRound;

        public MainForm()
        {
            settings.Load();
            Text = Proto.AppName + " " + Proto.Version + " 简体中文版 · 双端网卡 R3.1";
            BackColor = Theme.Bg;
            ForeColor = Theme.Text;
            Font = Theme.Ui;
            StartPosition = FormStartPosition.CenterScreen;
            Size = new Size(Theme.S(1480), Theme.S(900));
            MinimumSize = new Size(Theme.S(1000), Theme.S(640));
            ImageList icons = Theme.Icons();
            try
            {
                Bitmap bmp = new Bitmap(icons.Images[Theme.IcoConsole]);
                Icon = Icon.FromHandle(bmp.GetHicon());
            }
            catch (Exception) { }

            tray = new NotifyIcon();
            tray.Icon = Icon ?? SystemIcons.Application;
            tray.Text = Proto.AppName;
            tray.Visible = true;
            tray.Click += delegate
            {
                if (WindowState == FormWindowState.Minimized) WindowState = FormWindowState.Normal;
                Activate();
            };

            eng.Log = Log;
            eng.Finished = JobFinished;
            eng.AskLowSpace = AskLowSpace;
            eng.StreamInstall = settings.GetBool("stream_install", true);       // 0.38
            eng.StreamCleanup = settings.GetBool("stream_cleanup", true);
            eng.CleanUnfinished = settings.GetBool("unfinished_pkg_cleanup", true);     // 0.43
            int sourceRead;
            if (int.TryParse(settings.Get("source_read", "0"), out sourceRead) && sourceRead >= 0 && sourceRead <= 2) eng.SourceRead = sourceRead;
            int verifyLevel;                                                    // 0.40
            if (int.TryParse(settings.Get("verify_level", "0"), out verifyLevel) && verifyLevel >= 0 && verifyLevel < Engine.VerifyNames.Length)
                eng.VerifyLevel = verifyLevel;
            long warnGb;
            if (long.TryParse(settings.Get("low_space_warn_gb", "50"), out warnGb) && warnGb >= 0 && warnGb <= 4096)
                eng.LowSpaceWarnBytes = warnGb << 30;
            eng.Lz4On = settings.GetBool("lz4", true);
            int capMb;
            if (int.TryParse(settings.Get("inflight_mb", "700"), out capMb) && capMb >= 64 && capMb <= 8192) eng.InFlightCapMb = capMb;
            if (!settings.Has("inflight_mb")) settings.Set("inflight_mb", eng.InFlightCapMb.ToString());
            baseInFlightMb = eng.InFlightCapMb;
            int appValue;
            // 0.23: new names, so 0.22's saved 6000 MB and 8 pieces don't carry over
            if (int.TryParse(settings.Get("app_buffer_mb", "10000"), out appValue) && appValue >= 64 && appValue <= 11000 && appValue != 9000)   // 9000: the first 0.23 default, replaced by 10000
                appInFlightMb = appValue;       // 0.38: this had slid into the comment above (0.36), so the setting was never taken
            if (int.TryParse(settings.Get("app_pieces_ahead", "32"), out appValue) && appValue >= 1 && appValue <= 32) appAhead = appValue;
            if (!settings.Has("app_buffer_mb")) settings.Set("app_buffer_mb", appInFlightMb.ToString());
            if (!settings.Has("app_pieces_ahead")) settings.Set("app_pieces_ahead", appAhead.ToString());
            eng.AppSmallFirst = settings.GetBool("app_small_first", true);
            if (!settings.Has("app_small_first")) settings.SetBool("app_small_first", eng.AppSmallFirst);
            int hugeWriters;
            if (int.TryParse(settings.Get("huge_writers", "8"), out hugeWriters) && hugeWriters >= 1 && hugeWriters <= 16) eng.HugeWriters = hugeWriters;
            if (!settings.Has("huge_writers")) settings.Set("huge_writers", eng.HugeWriters.ToString());
            int appHugeWriters;
            if (int.TryParse(settings.Get("app_huge_writers", "1"), out appHugeWriters) && appHugeWriters >= 1 && appHugeWriters <= 16) eng.AppHugeWriters = appHugeWriters;
            if (!settings.Has("app_huge_writers")) settings.Set("app_huge_writers", eng.AppHugeWriters.ToString());
            int driveValue;     // 0.34: a send to the internal drive takes only the links its ~230 MB/s needs
            if (int.TryParse(settings.Get("internal_drive_mb", "230"), out driveValue) && driveValue >= 0 && driveValue <= 20000) eng.InternalDriveMb = driveValue;
            if (!settings.Has("internal_drive_mb")) settings.Set("internal_drive_mb", eng.InternalDriveMb.ToString());
            if (int.TryParse(settings.Get("internal_inflight_mb", "1024"), out driveValue) && driveValue >= 64 && driveValue <= 11000) eng.InternalInFlightMb = driveValue;
            if (!settings.Has("internal_inflight_mb")) settings.Set("internal_inflight_mb", eng.InternalInFlightMb.ToString());
            int streamValue;    // 0.41: a fast install's body: one piece size on every link, and a cap of its own on what is unanswered
            if (int.TryParse(settings.Get("stream_piece_mb", "8"), out streamValue) && streamValue >= 4 && streamValue <= 32) eng.StreamPieceMb = streamValue;
            if (!settings.Has("stream_piece_mb")) settings.Set("stream_piece_mb", eng.StreamPieceMb.ToString());
            if (int.TryParse(settings.Get("stream_inflight_mb", "2048"), out streamValue) && (streamValue == 0 || (streamValue >= 256 && streamValue <= 11000))) eng.StreamInFlightMb = streamValue;
            if (!settings.Has("stream_inflight_mb")) settings.Set("stream_inflight_mb", eng.StreamInFlightMb.ToString());
            if (int.TryParse(settings.Get("link_test_gb", "30"), out streamValue) && streamValue >= 4 && streamValue <= 200) eng.LinkTestGb = streamValue;
            if (!settings.Has("link_test_gb")) settings.Set("link_test_gb", eng.LinkTestGb.ToString());
            eng.EthernetToo = settings.GetBool("ethernet", false);
            eng.WifiToo = settings.GetBool("cn_lan", true);
            foreach (string ext in settings.Get("lz4skip", "").Split(new char[] { ',' }, StringSplitOptions.RemoveEmptyEntries))
                eng.LzSkipAdd(ext);

            Controls.Add(BuildBody(icons));
            Controls.Add(BuildLogLine());
            Controls.Add(BuildTopBar());
            mainSplit.BringToFront();

            tick = new System.Windows.Forms.Timer();
            tick.Interval = 250;
            tick.Tick += delegate { OnTick(); };
            tick.Start();
            standby = new System.Windows.Forms.Timer();
            standby.Interval = 20000;
            standby.Tick += delegate { if (connected && !working && !eng.Busy) StartConnect(false, false, false, true); };
            standby.Start();

            HandleCreated += delegate { Theme.DarkTitle(this); };
            Shown += delegate
            {
                Theme.DarkTitle(this);
                PlaceSplits();
                local.Navigate(settings.Has("localPath") && Directory.Exists(settings.Get("localPath", "")) ? settings.Get("localPath", "") : null);
                local.LoadPlaces();
                remote.SetMessage("未连接。请在上方输入 PS5 的 IP 地址，然后点击“连接”。", false);
                if (hostBox.Text.Trim().Length > 0) StartConnect(autoBox.Checked, false, false, false);
            };
            Resize += delegate { PlaceSplits(); };
            FormClosing += delegate
            {
                SaveSettings();
                try { tray.Visible = false; tray.Dispose(); } catch (Exception) { }
                try { UsbPipe.CloseAll(); } catch (Exception) { }
                FlushLog(2000);      // 0.42: the log is written by its own thread: what it still holds goes out first
            };
        }

        // ---------------------------------------------------------------- layout

        Control BuildTopBar()
        {
            Panel bar = new Panel();
            bar.Dock = DockStyle.Top;
            bar.Height = Theme.S(46);
            bar.BackColor = Theme.Panel2;

            FlowLayoutPanel flow = new FlowLayoutPanel();
            flow.Dock = DockStyle.Fill;
            flow.WrapContents = false;
            flow.Padding = new Padding(Theme.S(10), Theme.S(6), 0, 0);
            flow.BackColor = Theme.Panel2;
            Label name = Theme.MakeLabel("Prospero 超级发送端", Theme.Text, Theme.Title);
            name.Margin = new Padding(0, Theme.S(4), Theme.S(2), 0);
            flow.Controls.Add(name);
            Label version = Theme.MakeLabel(Proto.Version, Theme.Accent, Theme.UiBold);
            version.Margin = new Padding(0, Theme.S(10), Theme.S(18), 0);
            flow.Controls.Add(version);
            flow.Controls.Add(Theme.MakeLabel("PS5 IP 地址", Theme.Dim, Theme.Ui));
            hostBox = Theme.MakeBox(settings.Get("host", ""), 120);
            hostBox.KeyDown += delegate(object sender, KeyEventArgs e)
            {
                if (e.KeyCode == Keys.Enter) { e.SuppressKeyPress = true; StartConnect(autoBox.Checked, false, false, false); }
            };
            flow.Controls.Add(hostBox);
            loaderBox = Theme.MakeBox(settings.Get("loaderPort", Proto.LoaderPort.ToString()), 52);
            connectButton = Theme.MakeButton("连接", true);
            connectButton.Click += delegate { StartConnect(autoBox.Checked, false, false, false); };
            flow.Controls.Add(connectButton);
            injectButton = Theme.MakeButton("注入接收端", false);
            injectButton.Click += delegate { StartConnect(true, false, true, false); };
            Button payloadsButton = Theme.MakeButton("载荷…", false);
            payloadsButton.Click += delegate { ShowPayloads(); };
            flow.Controls.Add(payloadsButton);
            Button receiverButton = Theme.MakeButton("接收端…", false);
            receiverButton.Click += delegate
            {
                if (receiverForm == null || receiverForm.IsDisposed)
                    receiverForm = new ReceiverForm(delegate { return hostBox.Text.Trim(); }, delegate { return eng.Busy; },
                                                    delegate { StartConnect(true, false, true, false); }, Log);
                if (!receiverForm.Visible) receiverForm.Show(this);
                receiverForm.Activate();
            };
            flow.Controls.Add(receiverButton);
            // 0.43: Safe Connect (the Safe Connect 1.1 app's update blocker, over FTP)
            safeButton = Theme.MakeButton("安全连接", false);
            safeButton.Click += delegate { ShowSafeConnect(); };
            flow.Controls.Add(safeButton);
            // 0.57: Backup & Safe Restore PS5/PS4 Saves
            Button savesButton = Theme.MakeButton("备份存档", false);
            savesButton.Click += delegate
            {
                if (!connected) { Info("请先连接 PS5。"); return; }
                using (SaveBackupForm f = new SaveBackupForm(delegate { return eng.Host; }, settings, Log))
                    f.ShowDialog(this);
            };
            flow.Controls.Add(savesButton);
            autoBox = Theme.MakeCheck("自动注入", settings.GetBool("autoInject", true));

            status = new Label();
            status.Dock = DockStyle.Right;
            status.Width = Theme.S(420);
            status.TextAlign = ContentAlignment.MiddleRight;
            status.Font = Theme.UiBold;
            status.ForeColor = Theme.Dim;
            status.Text = "未连接";
            status.Padding = new Padding(0, 0, Theme.S(14), 0);
            status.BackColor = Theme.Panel2;

            bar.Controls.Add(flow);
            bar.Controls.Add(status);
            flow.BringToFront();
            return bar;
        }

        Control BuildLogLine()
        {
            logLine = new Label();
            logLine.Dock = DockStyle.Bottom;
            logLine.Height = Theme.S(24);
            logLine.BackColor = Theme.Panel2;
            logLine.ForeColor = Theme.Dim;
            logLine.Font = Theme.Small;
            logLine.TextAlign = ContentAlignment.MiddleLeft;
            logLine.Padding = new Padding(Theme.S(10), 0, 0, 0);
            logLine.AutoEllipsis = true;
            logLine.Cursor = Cursors.Hand;
            logLine.Text = "就绪。点击此处查看日志。";
            logLine.Click += delegate
            {
                try { Process.Start(Settings.LogPath); } catch (Exception) { }
            };
            return logLine;
        }

        static SplitContainer MakeSplit(Orientation orientation)
        {
            SplitContainer s = new SplitContainer();
            s.Dock = DockStyle.Fill;
            s.Orientation = orientation;
            s.BackColor = Theme.Bg;
            s.SplitterWidth = Theme.S(5);
            s.Panel1.BackColor = Theme.Panel;
            s.Panel2.BackColor = Theme.Panel;
            return s;
        }

        Control BuildBody(ImageList icons)
        {
            mainSplit = MakeSplit(Orientation.Horizontal);
            browserSplit = MakeSplit(Orientation.Vertical);
            lowerSplit = MakeSplit(Orientation.Vertical);
            mainSplit.Panel1.Controls.Add(browserSplit);
            mainSplit.Panel2.Controls.Add(lowerSplit);

            local = new FilePane(new LocalSource(), icons);
            remote = new FilePane(new Ps5Source(delegate { return eng.Host; }), icons);
            local.Dock = DockStyle.Fill;
            remote.Dock = DockStyle.Fill;
            local.Command += OnCommand;
            remote.Command += OnCommand;
            remote.Dropped += delegate(FilePane pane, string[] files) { Upload(files, remote.Current); };
            local.DroppedInside += delegate(FilePane pane, string[] paths, string folder, bool copy) { LocalPaste(pane, paths, folder, !copy); };
            remote.DroppedInside += delegate(FilePane pane, string[] paths, string folder, bool copy)
            {
                if (NeedsReceiver86(copy ? "Copying from one PS5 folder to another" : "Moving from one PS5 folder to another")) CopyOnPs5(pane, paths, folder, !copy);
            };
            local.RemoteDropped += delegate(FilePane pane, string[] paths)
            {
                if (local.Current != null && NeedsReceiver86("Copying from the PS5 to the PC")) Download(local, paths, local.Current);
            };
            browserSplit.Panel1.Controls.Add(local);
            browserSplit.Panel2.Controls.Add(remote);
            XButtonFilter xfilter = new XButtonFilter(local, remote);
            Application.AddMessageFilter(xfilter);
            FormClosed += delegate { Application.RemoveMessageFilter(xfilter); };

            // the queue
            queueList = new ListView();
            Theme.StyleList(queueList);
            queueList.Dock = DockStyle.Fill;
            queueList.Columns.Add("任务", Theme.S(200));
            queueList.Columns.Add("目标", Theme.S(170));
            queueList.Columns.Add("大小", Theme.S(80), HorizontalAlignment.Right);
            queueList.Columns.Add("进度", Theme.S(150));
            queueList.Columns.Add("状态", Theme.S(240));
            queueList.Resize += delegate { Theme.FillColumn(queueList, 4); };
            FlowLayoutPanel queueBar = MakeBar("传输任务");
            pauseButton = Theme.MakeButton("暂停", false);
            pauseButton.Enabled = false;
            pauseButton.Click += delegate
            {
                eng.Paused = !eng.Paused;
                Log(eng.Paused ? "transfer paused (finishing in-flight pieces...)" : "transfer resumed");
            };
            cancelButton = Theme.MakeButton("取消传输", false);
            cancelButton.FlatAppearance.BorderColor = Theme.Bad;
            cancelButton.Click += delegate { eng.Paused = false; CancelJobs(false); };
            cancelAllButton = Theme.MakeButton("全部取消", false);
            cancelAllButton.Click += delegate { eng.Paused = false; CancelJobs(true); };
            Button clear = Theme.MakeButton("清除已完成", false);
            clear.Click += delegate { eng.ClearFinished(); };
            notifyBox = Theme.MakeCheck("完成后通知", settings.GetBool("notify", true));
            queueBar.Controls.Add(pauseButton);
            queueBar.Controls.Add(cancelButton);
            queueBar.Controls.Add(cancelAllButton);
            ps5CancelButton = Theme.MakeButton("取消主机复制", false);      // 0.21: a copy on the PS5, or one from the PS5 to the PC
            ps5CancelButton.Enabled = false;
            ps5CancelButton.Click += delegate
            {
                if (!ps5Busy) return;
                ps5Cancel = true;
                Log("cancelling the PS5 copy...");
            };
            queueBar.Controls.Add(ps5CancelButton);
            queueBar.Controls.Add(clear);
            queueBar.Controls.Add(notifyBox);
            ContextMenuStrip queueMenu = new ContextMenuStrip();
            queueMenu.Renderer = new ToolStripProfessionalRenderer(new DarkColors());
            queueMenu.BackColor = Theme.Panel2;
            queueMenu.ShowImageMargin = false;
            ToolStripMenuItem cancelItem = new ToolStripMenuItem("取消传输");
            cancelItem.ForeColor = Theme.Text;
            cancelItem.ShortcutKeyDisplayString = "Del";
            cancelItem.Click += delegate { CancelJobs(false); };
            queueMenu.Items.Add(cancelItem);
            queueList.ContextMenuStrip = queueMenu;
            queueList.KeyDown += delegate(object sender, KeyEventArgs e)
            {
                if (e.KeyCode == Keys.Delete) { e.Handled = true; CancelJobs(false); }
            };
            lowerSplit.Panel1.Controls.Add(queueList);
            lowerSplit.Panel1.Controls.Add(queueBar);
            queueList.BringToFront();

            // the links
            graph = new SpeedGraph();
            graph.Dock = DockStyle.Fill;
            linkList = new ListView();
            Theme.StyleList(linkList);
            linkList.Dock = DockStyle.Bottom;
            linkList.Height = Theme.S(176);            // 0.16: room for 6 links; FitLinks sizes it to the rows
            linkList.CheckBoxes = true;
            linkList.MultiSelect = false;
            linkList.ShowItemToolTips = true;
            linkList.Columns.Add("电脑网卡", Theme.S(135));
            linkList.Columns.Add("电脑 IP", Theme.S(107));
            linkList.Columns.Add("PS5 网卡 / IP", Theme.S(182));
            linkList.Columns.Add("参考速度", Theme.S(70), HorizontalAlignment.Right);
            linkList.Columns.Add("连接数", Theme.S(52), HorizontalAlignment.Right);
            linkList.Columns.Add("当前", Theme.S(76), HorizontalAlignment.Right);
            linkList.Columns.Add("峰值", Theme.S(76), HorizontalAlignment.Right);
            linkList.Columns.Add("累计", Theme.S(78), HorizontalAlignment.Right);
            linkList.Columns.Add("状态", Theme.S(200));
            linkList.Resize += delegate { Theme.FillColumn(linkList, 8); };
            linkList.ItemChecked += delegate(object sender, ItemCheckedEventArgs e)
            {
                Route r = e.Item.Tag as Route;
                if (fillingLinks || r == null) return;
                r.Enabled = e.Item.Checked;
                settings.SetBool("use." + r.Remote, r.Enabled);
            };
            ContextMenuStrip linkMenu = new ContextMenuStrip();
            linkMenu.Renderer = new ToolStripProfessionalRenderer(new DarkColors());
            linkMenu.BackColor = Theme.Panel2;
            linkMenu.ShowImageMargin = false;
            foreach (int count in new int[] { 1, 2, 4, 6, 8, 12, 16 })
            {
                int n = count;
                ToolStripMenuItem item = new ToolStripMenuItem(n + (n == 1 ? " connection" : " connections"));
                item.ForeColor = Theme.Text;
                item.Click += delegate
                {
                    if (linkList.SelectedItems.Count == 0) return;
                    Route r = linkList.SelectedItems[0].Tag as Route;
                    if (r == null) return;
                    r.Threads = n;
                    settings.Set("conns." + r.Remote, n.ToString());
                    Log(r.Name + ": " + n + " connections from the next send on");
                };
                linkMenu.Items.Add(item);
            }
            linkList.ContextMenuStrip = linkMenu;

            FlowLayoutPanel options = MakeBar("网络链路");
            options.Dock = DockStyle.Bottom;
            lz4Box = Theme.MakeCheck("LZ4 压缩", eng.Lz4On);
            ethBox = Theme.MakeCheck("同时使用 PS5 直连网线", eng.EthernetToo);
            wifiBox = Theme.MakeCheck("同时使用家庭网络（路由器有线 / Wi-Fi）", eng.WifiToo);
            lz4Box.CheckedChanged += delegate { eng.Lz4On = lz4Box.Checked; };
            ethBox.CheckedChanged += delegate { eng.EthernetToo = ethBox.Checked; };
            wifiBox.CheckedChanged += delegate { eng.WifiToo = wifiBox.Checked; };
            // 0.30: the PS5's Realtek adapters ask a network for an address (receiver 89), for an adapter
            // plugged into a switch or router; one cabled straight to the PC works as before either way
            netBox = Theme.MakeCheck("USB 网卡通过交换机或路由器连接", settings.GetBool("cn_switch", true));
            netBox.CheckedChanged += delegate { SaveSettings(); SetLaneNetwork(netBox.Checked, false); };
            graphSent = false;
            // 0.37: the switches and tools are in one Options menu (the bar ran off the window's edge). The check
            // boxes stay as they were, unshown: the menu's ticks follow them and set them, so nothing else changes.
            ContextMenuStrip optionsMenu = new ContextMenuStrip();
            optionsMenu.Renderer = new ToolStripProfessionalRenderer(new DarkColors());
            optionsMenu.BackColor = Theme.Panel2;
            optionsMenu.ShowImageMargin = false;
            optionsMenu.ShowCheckMargin = true;
            List<KeyValuePair<ToolStripMenuItem, CheckBox>> ticks = new List<KeyValuePair<ToolStripMenuItem, CheckBox>>();
            foreach (CheckBox box in new CheckBox[] { lz4Box, ethBox, wifiBox, netBox })
            {
                CheckBox b = box;
                ToolStripMenuItem item = new ToolStripMenuItem(b.Text);
                item.ForeColor = Theme.Text;
                item.Checked = b.Checked;
                item.Click += delegate { b.Checked = !b.Checked; };
                b.CheckedChanged += delegate { item.Checked = b.Checked; };
                optionsMenu.Items.Add(item);
                ticks.Add(new KeyValuePair<ToolStripMenuItem, CheckBox>(item, b));
            }
            optionsMenu.Opening += delegate { foreach (KeyValuePair<ToolStripMenuItem, CheckBox> t in ticks) t.Key.Checked = t.Value.Checked; };
            // 0.40: how much of a fast install the PS5 reads back from its drive (receiver app 0.54+). The choice is
            // kept in settings.ini (verify_level) and written to the PS5's receiver.conf before each fast install.
            optionsMenu.Items.Add(new ToolStripSeparator());
            ToolStripMenuItem verifyMenu = OptionsItem("校验级别", delegate { });
            ToolStripDropDownMenu verifyDrop = verifyMenu.DropDown as ToolStripDropDownMenu;
            if (verifyDrop != null)
            {
                verifyDrop.Renderer = new ToolStripProfessionalRenderer(new DarkColors());
                verifyDrop.BackColor = Theme.Panel2;
                verifyDrop.ShowImageMargin = false;
                verifyDrop.ShowCheckMargin = true;
            }
            List<ToolStripMenuItem> verifyItems = new List<ToolStripMenuItem>();
            for (int vIndex = 0; vIndex < Engine.VerifyNames.Length; vIndex++)
            {
                int vLevel = vIndex;
                ToolStripMenuItem vItem = new ToolStripMenuItem(Engine.VerifyNames[vLevel]);
                vItem.ForeColor = Theme.Text;
                vItem.ToolTipText = Engine.VerifyHelp[vLevel];
                vItem.Checked = eng.VerifyLevel == vLevel;
                vItem.Click += delegate
                {
                    eng.VerifyLevel = vLevel;
                    settings.Set("verify_level", vLevel.ToString());
                    settings.Save();
                    foreach (ToolStripMenuItem vOther in verifyItems) vOther.Checked = vOther == vItem;
                    Log("校验级别：" + Engine.VerifyNames[vLevel] + "（下次快速安装时生效）");
                };
                verifyItems.Add(vItem);
                verifyMenu.DropDownItems.Add(vItem);
            }
            optionsMenu.Items.Add(verifyMenu);
            Button optionsButton = Theme.MakeButton("选项 \u25BE", false);
            optionsButton.Click += delegate { optionsMenu.Show(optionsButton, new Point(0, optionsButton.Height)); };
            options.Controls.Add(optionsButton);
            Button donglesButton = Theme.MakeButton("配置网卡", false);
            donglesButton.Click += delegate { ConfigureDongles(); };
            options.Controls.Add(donglesButton);
            linkTotals = Theme.MakeLabel("合计  0.0 MB/s    累计  0 B", Theme.Accent, Theme.UiBold);
            linkTotals.Margin = new Padding(Theme.S(10), Theme.S(9), 0, 0);
            options.Controls.Add(linkTotals);

            lowerSplit.Panel2.Controls.Add(graph);
            lowerSplit.Panel2.Controls.Add(options);
            lowerSplit.Panel2.Controls.Add(linkList);
            graph.BringToFront();
            return mainSplit;
        }

        static FlowLayoutPanel MakeBar(string caption)
        {
            FlowLayoutPanel bar = new FlowLayoutPanel();
            bar.Dock = DockStyle.Top;
            bar.Height = Theme.S(34);
            bar.WrapContents = false;
            bar.BackColor = Theme.Panel2;
            bar.Padding = new Padding(Theme.S(6), 0, 0, 0);
            Label label = Theme.MakeLabel(caption, Theme.Dim, Theme.UiBold);
            label.Margin = new Padding(Theme.S(2), Theme.S(9), Theme.S(8), 0);
            bar.Controls.Add(label);
            return bar;
        }

        void PlaceSplits()
        {
            if (placedSplits || mainSplit.Height < Theme.S(300) || mainSplit.Width < Theme.S(600)) return;
            placedSplits = true;
            try
            {
                mainSplit.SplitterDistance = (int)(mainSplit.Height * 0.56);
                browserSplit.SplitterDistance = browserSplit.Width / 2;
                lowerSplit.SplitterDistance = (int)(lowerSplit.Width * 0.44);
            }
            catch (Exception) { }
        }

        // ---------------------------------------------------------------- log and settings

        // 0.42: the log file is written by a thread of its own. Before, the thread that logged a line appended it to
        // the file itself, one line at a time under a lock. When one append hangs, every thread that logs after it
        // stops behind it. That fits the send of 2026-11-30 15:49: no traffic line for 34 s after the one of
        // 15:49:56, and when LzResult's line came, written while it held the lock every piece asks for, all 44
        // connections stood still for 8 s.
        readonly Queue<string> logQueue = new Queue<string>();
        Thread logThread;
        bool logIdle = true;
        string logNote;

        void Log(string text)
        {
            string line = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") + " " + text;
            lock (logQueue)
            {
                logLines.Add(line);
                logQueue.Enqueue(line);
                logIdle = false;
                if (logThread == null)
                {
                    logThread = new Thread(LogWriter);
                    logThread.IsBackground = true;
                    logThread.Name = "log";
                    logThread.Start();
                }
                Monitor.PulseAll(logQueue);
            }
            Post(delegate { logLine.Text = text; });
        }

        /// <summary>Appends what has been logged to the log file, all the waiting lines in one go.</summary>
        void LogWriter()
        {
            string path = null;
            for (;;)
            {
                string[] batch;
                lock (logQueue)
                {
                    while (logQueue.Count == 0)
                    {
                        logIdle = true;
                        Monitor.PulseAll(logQueue);
                        Monitor.Wait(logQueue);
                    }
                    batch = logQueue.ToArray();
                    logQueue.Clear();
                }
                StringBuilder text = new StringBuilder();
                foreach (string line in batch) text.Append(line).Append(Environment.NewLine);
                long began = Stopwatch.GetTimestamp();
                try
                {
                    if (path == null) path = Settings.LogPath;
                    File.AppendAllText(path, text.ToString());
                }
                catch (Exception) { path = null; }
                double seconds = (Stopwatch.GetTimestamp() - began) / (double)Stopwatch.Frequency;
                // a slow log file is said in the log itself, once per slow write (not for the line that says so)
                if (seconds >= 1.0 && !(batch.Length == 1 && (object)batch[0] == (object)logNote))
                {
                    string note = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss") + " " + string.Format(
                        "log: the log file took {0:0.0} s to take {1} line{2} ({3}); the send did not wait for it",
                        seconds, batch.Length, batch.Length == 1 ? "" : "s", path ?? "it could not be written");
                    lock (logQueue)
                    {
                        logNote = note;
                        logLines.Add(note);
                        logQueue.Enqueue(note);
                    }
                }
            }
        }

        /// <summary>Waits, at most ms, until every logged line is in the file: for when the app closes.</summary>
        void FlushLog(int ms)
        {
            long until = DateTime.UtcNow.Ticks + ms * TimeSpan.TicksPerMillisecond;
            lock (logQueue)
            {
                while (logThread != null && !logIdle)
                {
                    long left = (until - DateTime.UtcNow.Ticks) / TimeSpan.TicksPerMillisecond;
                    if (left <= 0) break;
                    Monitor.Wait(logQueue, (int)left);
                }
            }
        }

        // ---------------------------------------------------------------- 0.37: Link tune (LinkTune.cs)

        ToolStripMenuItem tuneButton;     // the Options menu's "链路调优" (its text says "停止调优" while one runs)
        LinkTune tune;

        static ToolStripMenuItem OptionsItem(string text, EventHandler click)
        {
            ToolStripMenuItem item = new ToolStripMenuItem(text);
            item.ForeColor = Theme.Text;
            item.Click += click;
            return item;
        }

        void LinkTuneClicked()
        {
            if (tune != null && tune.Running) { tune.Stop(); tuneButton.Text = "正在停止…"; return; }
            List<Route> routes;
            lock (eng.Gate) routes = new List<Route>(eng.Routes);
            Route lane = LinkTune.PickLane(routes);
            if (eng.Host.Length == 0 || lane == null)
            {
                Info("Link tune needs a Realtek lane (an RTL8159, RTL8157 or RTL8156 dongle) that the PS5's receiver drives. Press Connect first.");
                return;
            }
            if (eng.Busy) { Info("Link tune needs the PS5 to itself: wait for the sends to finish, or stop them."); return; }
            string ask = "Link tune tries this PC's send settings on " + lane.Name + " (" + lane.Remote + "): connections, pieces on their way and " +
                         "the in-flight cap.\n\nAbout 25 runs of 6 GB each, 5 to 10 minutes. Everything goes to /dev/null on the PS5: nothing is written " +
                         "to its drives, and none of its settings are changed (0.38). It makes a 1.5 GB test file in your TEMP folder and deletes it at " +
                         "the end. Don't start other sends meanwhile.\n\nThe best settings are kept if they beat the current ones by 3% or more; " +
                         "otherwise, or if you stop it, everything stays as it was.\n\nStart?";
            if (MessageBox.Show(this, ask, "链路调优", MessageBoxButtons.OKCancel, MessageBoxIcon.Information) != DialogResult.OK) return;
            tune = new LinkTune(eng, lane, Log);
            tuneButton.Text = "停止调优";
            LinkTune running = tune;
            Task.Factory.StartNew(delegate
            {
                string result = running.Run();
                Post(delegate
                {
                    tuneButton.Text = "链路调优";
                    if (result.StartsWith("Link tune: ") && result.Contains("Kept:"))
                    {
                        settings.Set("conns." + running.LaneRemote, running.KeptThreads.ToString());
                        settings.Set("ahead." + running.LaneRemote, running.KeptAhead.ToString());
                        settings.Set("inflight_mb", running.KeptCapMb.ToString());
                        settings.Save();
                    }
                    eng.ClearFinished();
                    Info(result);
                });
            });
        }

        /// <summary>0.41: the link ceiling test. A file is picked (a game's pkg), and its first link_test_gb go to
        /// /dev/null on the PS5 over the fast links, in the pieces and under the cap a fast install's body has.
        /// It shows in the transfers like a send; the log has the result, link by link.</summary>
        void LinkCeilingClicked()
        {
            if (eng.Host.Length == 0) { Info("Press Connect first: the link ceiling test sends to the PS5's receiver."); return; }
            if (eng.Busy) { Info("The link ceiling test needs the PS5 to itself: wait for the sends to finish, or stop them."); return; }
            string file;
            using (OpenFileDialog dialog = new OpenFileDialog())
            {
                dialog.Title = "Link ceiling test: pick a large file (a game's pkg) on the drive you install from";
                dialog.Filter = "Packages (*.pkg;*.fpkg)|*.pkg;*.fpkg|All files (*.*)|*.*";
                dialog.CheckFileExists = true;
                if (dialog.ShowDialog(this) != DialogResult.OK) return;
                file = dialog.FileName;
            }
            long size;
            try { size = new FileInfo(file).Length; }
            catch (Exception e) { Info("This PC can't read " + file + ": " + e.Message); return; }
            long sends = Math.Min(size, (long)eng.LinkTestGb << 30);
            string ask = "The first " + Theme.Size(sends) + " of " + Path.GetFileName(file) + " go to /dev/null on the PS5: its receiver takes them, " +
                         "counts them and drops them. Nothing is written to the PS5's drives and nothing is installed.\n\n" +
                         "They are sent the way a fast install's body is: over the fast links, in " + eng.StreamPieceMb + " MB pieces. The result " +
                         "is the most the links can bring with the PS5's drive idle; the log has it link by link, with how long this PC took to " +
                         "read each piece.\n\n(settings.ini: link_test_gb for more or less of the file.)\n\nStart?";
            if (MessageBox.Show(this, ask, "Link ceiling test", MessageBoxButtons.OKCancel, MessageBoxIcon.Information) != DialogResult.OK) return;
            eng.EnqueueLinkTest(file);
        }

        /// <summary>0.37: the warning before an install that would leave the PS5's drive nearly full
        /// (settings.ini: low_space_warn_gb, 0 for never). Runs on the send's thread; the box is on the window's.</summary>
        bool AskLowSpace(string drive, long left, long need)
        {
            string text = string.Format(
                "After this install the PS5's {0} will have only {1} free (it needs {2}).\n\n" +
                "With that little room left:\n" +
                "  \u2022 the game's updates and other installs may not fit,\n" +
                "  \u2022 the drive's writes get slower as it fills,\n" +
                "  \u2022 if the PS5 loses power during a write, a nearly full drive has less room to recover " +
                "and the risk of damaged data is higher.\n\n" +
                "Install anyway?", drive, Theme.Size(left), Theme.Size(need));
            bool go = false;
            try
            {
                Invoke((MethodInvoker)delegate
                {
                    go = MessageBox.Show(this, text, "Little space left on the PS5", MessageBoxButtons.YesNo,
                                         MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) == DialogResult.Yes;
                });
            }
            catch (Exception) { return true; }        // the window is closing: no one to ask
            return go;
        }

        void Post(MethodInvoker action)
        {
            try
            {
                if (IsDisposed || !IsHandleCreated) return;
                BeginInvoke(action);
            }
            catch (Exception) { }
        }

        void SaveSettings()
        {
            settings.Set("host", hostBox.Text.Trim());
            settings.Set("loaderPort", loaderBox.Text.Trim());
            settings.SetBool("autoInject", autoBox.Checked);
            settings.SetBool("lz4", lz4Box.Checked);
            settings.SetBool("ethernet", ethBox.Checked);
            settings.SetBool("cn_lan", wifiBox.Checked);
            settings.SetBool("cn_switch", netBox.Checked);
            settings.SetBool("notify", notifyBox.Checked);
            if (local.Current != null) settings.Set("localPath", local.Current);
            lock (eng.LzSkipExt) settings.Set("lz4skip", string.Join(",", new List<string>(eng.LzSkipExt).ToArray()));
            settings.Save();
        }

        /// <summary>0.30: tells the receiver whether its Realtek adapters are to ask a network for an address
        /// (/data/prospero-sender/lane-network.conf, read by receiver 89 every 2 seconds). quiet: at Connect, to
        /// bring the PS5 in line with the box; nothing is logged when it is off there.</summary>
        void SetLaneNetwork(bool on, bool quiet)
        {
            string host = eng.Host;
            int version = eng.ReceiverVersion;
            if (!connected || string.IsNullOrEmpty(host))
            {
                if (!quiet) Log("dongles on a network switch: " + (on ? "on" : "off") + " from the next Connect (the PS5 isn't connected now)");
                return;
            }
            if (version < 89)
            {
                if (!quiet && on) Log("dongles on a network switch needs receiver 89 (Prospero Receiver App 0.9); the PS5 runs receiver " + version);
                return;
            }
            Task.Factory.StartNew(delegate
            {
                try
                {
                    bool taken;
                    using (Svc svc = new Svc(host))
                        taken = svc.Write("/data/prospero-sender/lane-network.conf", Encoding.UTF8.GetBytes(
                            "# " + Proto.AppName + " " + Proto.Version + ": \"Dongles on a network switch\"\nnetwork = " + (on ? "1" : "0") + "\n"));
                    if (!taken) { Log("dongles on a network switch: the receiver didn't take lane-network.conf"); return; }
                    if (quiet) return;
                    Log(on ? "dongles on a network switch: on. A Realtek adapter on a switch or router asks it for an address; the link shows here in about 10 seconds. One cabled straight to the PC works as before."
                           : "dongles on a network switch: off. The adapters are for cables straight to the PC.");
                    if (on) Log("dongles on a network switch: Configure dongles now sets Jumbo Packet to " + (Dongles.SwitchMaxFrame + 14) +
                                " bytes at most (" + Dongles.SwitchMaxFrame + "-byte frames). A port set higher keeps its setting until Configure dongles is pressed.");
                    Thread.Sleep(on ? 9000 : 4000);         // the address is asked for and given
                    Post(delegate { if (!working && !eng.Busy) StartConnect(false, false, false, true); });
                }
                catch (Exception e)
                {
                    if (!quiet) Log("dongles on a network switch: not set (" + e.Message + ")");
                }
            });
        }

        void SetStatus(string text, Color color)
        {
            status.Text = text;
            status.ForeColor = color;
        }

        void Info(string text)
        {
            MessageBox.Show(this, text, Proto.AppName, MessageBoxButtons.OK, MessageBoxIcon.Information);
        }

        // ---------------------------------------------------------------- connecting

        /// <summary>Checks the receiver, injects it when asked, and finds the links. quiet: the
        /// 20-second standby check, which changes nothing on screen unless something changed.</summary>
        void StartConnect(bool inject, bool autoLaunch, bool force, bool quiet)
        {
            string host = hostBox.Text.Trim();
            IPAddress parsed;
            int loaderPort;
            if (!IPAddress.TryParse(host, out parsed) || parsed.AddressFamily != AddressFamily.InterNetwork)
            {
                if (!quiet) Info("Type the PS5's IP address first, for example 192.168.1.55.");
                return;
            }
            if (!int.TryParse(loaderBox.Text.Trim(), out loaderPort) || loaderPort < 1 || loaderPort > 65535) loaderPort = Proto.LoaderPort;
            if (working) return;
            if (force && eng.Busy)
            {
                Info("A transfer is running. Stop it before replacing the receiver.");
                return;
            }
            working = true;
            int round = ++connectRound;
            if (!quiet)
            {
                searchingConnect = true;
                connectButton.Enabled = false;
                injectButton.Enabled = false;
                SetStatus("正在连接…", Theme.Warn);
                SaveSettings();
            }
            Task.Factory.StartNew(delegate { Connect(host, loaderPort, inject, autoLaunch, force, quiet, round); });
        }

        void Connect(string host, int loaderPort, bool inject, bool autoLaunch, bool force, bool quiet, int round)
        {
            int version;
            string line, note = "";
            bool up = Proto.Status(host, Proto.Port, 2500, out version, out line);
            // 0.22: nothing is injected. The receiver is Prospero Receiver App or Receiver Payload ELF.
            inject = false;
            force = false;
            if (!up) note = "The receiver doesn't answer at " + host + ". Start \"Prospero Receiver App\" (or send receiver-payload-0.57.elf) on the PS5, then press Connect.";
            bool app = up && line.IndexOf("slipstream: off", StringComparison.Ordinal) >= 0;
            if (up)         // a status call that fails during a send changes nothing
            {
                Links.AppAhead = app ? appAhead : 8;   // 0.46: 8 pieces ahead for payload ELF so 5G/10G links don't stall on ACKs
                eng.AppReceiver = app;
                eng.InFlightCapMb = app ? appInFlightMb : baseInFlightMb;   // 0.57: full 700 MB cap for folder sends; direct-stream PKGs cap to 176 MB in Engine.cs
                Proto.IoTimeoutMs = app ? 120000 : 30000;      // 0.23: an answer may wait behind 9 GB of pieces
            }
            if (up && !quiet)
                Log(app ? "Prospero Receiver App answers: up to " + appAhead + " pieces ahead per connection on the fast links, up to " + appInFlightMb + " MB held in the PS5's game memory (settings.ini: app_pieces_ahead, app_buffer_mb)"
                        : "a payload receiver answers, not Prospero Receiver App: start the app on the PS5 for the large memory buffer (sending as 0.21 did meanwhile)");
            if (force || (!up && inject))
            {
                try
                {
                    byte[] elf = Proto.ReceiverElf();
                    if (elf == null) throw new IOException("this exe carries no receiver");
                    if (up)
                    {
                        Log("asking receiver " + version + " to quit so the built-in receiver " + Proto.ReceiverVersion + " can take its place");
                        Quit(host);
                        for (int i = 0; i < 12 && Proto.Status(host, Proto.Port, 800, out version, out line); i++) Thread.Sleep(300);
                    }
                    Log("sending " + Proto.ReceiverResource + " to the ELF loader at " + host + ":" + loaderPort);
                    Proto.SendPayload(host, loaderPort, elf);
                    up = false;
                    for (int waited = 0; waited < Proto.StartupWaitMs && !up; waited += 500)
                    {
                        Thread.Sleep(500);
                        up = Proto.Status(host, Proto.Port, 1000, out version, out line);
                    }
                    if (up)
                    {
                        Log("receiver " + version + " started");
                        Thread.Sleep(2500);               // its USB adapter lanes come up a few seconds after it does
                        Proto.Status(host, Proto.Port, 1500, out version, out line);
                    }
                    else note = "The receiver was sent but doesn't answer: check the PS5's notifications.";
                }
                catch (Exception e)
                {
                    note = "The ELF loader at " + host + ":" + loaderPort + " did not take the receiver (" + e.Message + "). Is the loader running?";
                    up = Proto.Status(host, Proto.Port, 1500, out version, out line);
                }
                if (note.Length > 0) Log(note);
            }
            List<Route> routes = new List<Route>();
            if (up)
            {
                List<string> trace = new List<string>();
                try
                {
                    routes = Links.Detect(host, line, trace);
                    Links.Check(routes);
                    foreach (Route r in routes) trace.Add("link " + r.Name + (r.Up ? ": answers" : ": does not answer"));
                }
                catch (Exception e)
                {
                    trace.Add("the links could not be listed: " + e);
                }
                if (!quiet)
                {
                    foreach (string step in trace) Log("links: " + step);
                    string cpus = ReceiverConf.CpuLine(host);
                    if (cpus.Length > 0) Log(cpus);
                }
            }
            Post(delegate { Connected(host, up, version, line, routes, note, quiet, round); });
        }

        void PollTelemetry(string host)
        {
            if (string.IsNullOrEmpty(host)) return;
            if (Interlocked.CompareExchange(ref healthPolling, 1, 0) != 0) return;
            Task.Factory.StartNew(delegate
            {
                try
                {
                    int cpuC = -1, m2C = -1, m2Used = -1;
                    long intFree = 0, intTotal = 0, m2Free = 0, m2Total = 0;
                    using (Svc svc = new Svc(host))
                    {
                        svc.SetTimeout(2500);
                        svc.Space("/data", out intFree, out intTotal);
                        svc.Space("/mnt/ext1", out m2Free, out m2Total);
                        svc.Health(out cpuC, out m2C, out m2Used);
                    }
                    Post(delegate
                    {
                        if (connected) remote.SetTelemetry(cpuC, intFree, intTotal, m2Free, m2Total, m2C, m2Used);
                    });
                }
                catch (Exception) { }
                finally { Interlocked.Exchange(ref healthPolling, 0); }
            });
        }

        static void Quit(string host)
        {
            Socket s = null;
            try
            {
                s = Proto.Connect(null, host, Proto.Port, 2000);
                byte[] p = Proto.Packet(Proto.OpQuit, false, 0, 0, 0, 0, new byte[0]);
                Proto.SendAll(s, p, p.Length);
                Thread.Sleep(200);
            }
            catch (Exception) { }
            finally { Proto.Close(s); }
        }

        void Connected(string host, bool up, int version, string line, List<Route> routes, string note, bool quiet, int round)
        {
            working = false;
            searchingConnect = false;
            connectButton.Enabled = true;
            injectButton.Enabled = true;
            if (round != connectRound) return;
            bool was = connected;
            if (eng.Busy && quiet) return;                // a send started meanwhile: its links stay as they are
            connected = up;
            if (up) PollTelemetry(host);
            else remote.ClearTelemetry();
            bool hasDongle = false;
            foreach (Route r in routes) if (r.Lane && r.Up) { hasDongle = true; break; }
            if (!up || hasDongle) searchLinksUntil = DateTime.MinValue;
            else if (!was || !quiet)
            {
                searchLinksUntil = DateTime.Now.AddSeconds(30);
                nextSearchPoll = DateTime.Now.AddMilliseconds(1500);
            }
            lastStatus = up ? line : "";
            eng.Host = host;
            eng.ReceiverVersion = up ? version : 0;
            eng.InstallLocFlip = up && line != null && line.IndexOf(Proto.InstallLocToken, StringComparison.Ordinal) >= 0;   // 0.46
            foreach (Route r in routes)
            {
                r.Stat = eng.StatFor(r.Remote);
                r.Enabled = settings.GetBool("use." + r.Remote, true);
                int chosen;
                if (int.TryParse(settings.Get("conns." + r.Remote, ""), out chosen) && chosen >= 1 && chosen <= 32) r.Threads = chosen;
                if (int.TryParse(settings.Get("ahead." + r.Remote, ""), out chosen) && chosen >= 1 && chosen <= 8) r.Ahead = chosen;   // 0.37: Link tune
            }
            lock (eng.Gate) eng.Routes = routes;
            FillLinks(routes);
            if (!up)
            {
                SetStatus("接收端未运行", Theme.Bad);
                remote.SetMessage(note.Length > 0 ? note : "The receiver doesn't answer at " + host + ". Start \"Prospero Receiver App\" from the PS5's home screen, then press Connect.", true);
                return;
            }
            int live = 0;
            foreach (Route r in routes) if (r.Up) live++;
            string text = "接收端 " + version + "  |  " + live + " 条链路在线";
            if (version < Proto.ReceiverVersion) text += "  |  older than built-in " + Proto.ReceiverVersion;
            if (!quiet || !was) SetLaneNetwork(netBox.Checked, true);       // 0.30: the PS5's switch follows the box
            if (!quiet || !was) eng.SweepSoon();                              // 0.43: unfinished pkgs an earlier send left
            if (Slipstream.State(line) == "engaged") text += "  |  Slipstream engaged";
            List<Route> mtuBad = new List<Route>();
            List<Route> usb2Bad = new List<Route>();
            bool mtuRealWarn = false;
            foreach (Route r in routes)
            {
                if (MtuMismatch(r))
                {
                    mtuBad.Add(r);
                    if (r.LocalMtu > r.Mtu) mtuRealWarn = true;
                }
                if (PcOnUsb2(r)) usb2Bad.Add(r);
            }
            if (mtuRealWarn) text += "  |  MTU mismatch — run Configure dongles";
            else if (mtuBad.Count > 0) text += "  |  可选巨型帧";
            if (usb2Bad.Count > 0) text += "  |  PC port on USB 2.0 (480M cap)";
            SetStatus(text, (version < Proto.ReceiverVersion || mtuRealWarn || usb2Bad.Count > 0) ? Theme.Warn : Theme.Good);
            if (!quiet || !was)
            {
                Log("connected to receiver " + version + (line.Length > 0 ? ": " + line : ""));
                foreach (Route r in routes)
                    if (SmallFrames(r))
                        Log(r.Name + ": the PS5 is getting ~" + r.FrameAvg + "-byte frames from the PC, not " + r.Mtu + ". Press Configure dongles.");
                foreach (Route r in mtuBad)
                {
                    if (r.LocalMtu > r.Mtu)
                        Log("WARNING: " + r.Name + " PC MTU (" + r.LocalMtu + ") is larger than PS5 MTU (" + r.Mtu + ") — jumbo frames may fragment or drop. Run Configure dongles.");
                    else
                        Log(r.Name + "：电脑 MTU 为 " + r.LocalMtu + "，PS5 支持 " + r.Mtu + "。当前设置可正常使用，巨型帧为可选项。");
                }
                foreach (Route r in usb2Bad)
                    Log("WARNING: " + r.Name + " (" + r.Local + ") is running at PC USB 2.0 (480 Mbit/s cap ~40 MB/s) — flip the USB-C adapter or move to a USB 3.0/3.2 port.");
                remote.Navigate(remote.Current);
                remote.LoadPlaces();
            }
            if (mtuBad.Count > 0) WarnMtuMismatch(mtuBad);
            else lastMtuAlertKey = "";
            if (usb2Bad.Count > 0) WarnPcUsb2(usb2Bad);
            else lastUsb2AlertKey = "";
        }

        void FillLinks(List<Route> routes)
        {
            fillingLinks = true;
            linkList.BeginUpdate();
            linkList.Items.Clear();
            foreach (Route r in routes)
            {
                Meter m = MeterFor(r);
                bool knownLan = r.WiredHome;
                string speed = r.LocalMbps >= 1000 ? (r.LocalMbps / 1000.0).ToString("0.##") + "G" : r.LocalMbps + "M";
                string pc = r.Usb ? "USB 桥接" : r.LocalMbps <= 0 ? "系统路由" :
                    (r.LocalUsb.Length > 0 ? "USB " : r.LocalModel.IndexOf("PCIe", StringComparison.OrdinalIgnoreCase) >= 0 && r.LocalWired ? "内置 " : r.LocalWired ? "有线 " : "无线 ") + speed;
                string target = knownLan ? "主机网络" : r.Name;
                ListViewItem item = new ListViewItem(pc);
                item.ToolTipText = r.LocalModel + "  " + r.Local + " → " + target + "  " + r.Remote + "  ·  " + r.Kind;
                item.Tag = r;
                item.Checked = r.Enabled;
                item.UseItemStyleForSubItems = false;
                item.ForeColor = m.Line.Color;
                item.Font = Theme.UiBold;
                for (int i = 0; i < 8; i++) item.SubItems.Add("");
                item.SubItems[1].Text = r.Local ?? "自动";
                item.SubItems[2].Text = target + "  " + (r.Usb ? "" : r.Remote);
                item.SubItems[3].Text = (knownLan ? 110.0 : r.EstimateMb).ToString("0") + " MB/s";
                linkList.Items.Add(item);
            }
            linkList.EndUpdate();
            fillingLinks = false;
            FitLinks();
            Theme.FillColumn(linkList, 8);
        }

        /// <summary>0.16: the links table is as tall as its rows (6 at least, 8 at most), so every link
        /// shows without scrolling; the graph above it takes what is left.</summary>
        void FitLinks()
        {
            try
            {
                int row = linkList.Items.Count > 0 ? linkList.GetItemRect(0).Height : Theme.S(22);
                int rows = Math.Max(6, Math.Min(linkList.Items.Count, 8));
                int wanted = Theme.S(34) + rows * row + Theme.S(8);       // header, rows, a little air
                if (linkList.Height != wanted) linkList.Height = wanted;
            }
            catch (Exception) { }
        }

        bool driveTesting;

        /// <summary>0.25: asks Prospero Receiver App (0.2 or newer) for its M.2 write test and copies its
        /// report into the log as it grows. The app makes test data in game memory and writes it to
        /// the M.2 with 1 to 24 writers, then deletes it.</summary>
        void DriveTest(int kind)        // 0 the write test, 1 the lab, 2 (0.28) the read test
        {
            if (!connected)
            {
                Info("请先连接 PS5。");
                return;
            }
            if (eng.Busy || ps5Busy || driveTesting)
            {
                Info("Something is still running. Start the drive test when nothing is being sent or copied.");
                return;
            }
            bool lab = kind == 1;
            if (kind == 2)
            {
                if (MessageBox.Show(this, "Run the PS5 read test?\n\nProspero Receiver App (0.6 or newer) writes 8 files of 1 GB to the M.2, reads them back with 1 to 16 readers " +
                    "and a few piece sizes, then does a short read of the internal drive, and deletes everything. It takes about two minutes and needs about 10 GB free " +
                    "on the M.2 and 5 GB on the internal drive. Don't send anything until it has finished.", Proto.AppName, MessageBoxButtons.YesNo,
                    MessageBoxIcon.Question) != DialogResult.Yes) return;
            }
            else if (lab)
            {
                if (MessageBox.Show(this, "Run the PS5 drive lab?\n\nProspero Receiver App (0.5 or newer) writes 6 GB to the M.2 about 25 times, changing one thing each time " +
                    "(piece size, the system's cache, reserving, writing over old files, one file for all writers, three other ways of writing), then 18 GB the fastest way. " +
                    "About 170 GB is written and deleted; it takes three to five minutes and needs about 25 GB free on the M.2 and 4 GB on the internal drive. " +
                    "Don't send anything until it has finished.", Proto.AppName, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
            }
            else if (MessageBox.Show(this, "Run the PS5 drive test?\n\nProspero Receiver App fills 8 GB of game memory with test data and writes it to the M.2 " +
                "seven times (about 70 GB in all), with 1 to 24 writers, then deletes it. It takes one to two minutes and needs about 25 GB free on the M.2. " +
                "Don't send anything until it has finished.", Proto.AppName, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
            driveTesting = true;
            string host = eng.Host;
            Task.Factory.StartNew(delegate
            {
                string problem = null;
                List<string> report = new List<string>();
                try
                {
                    using (Svc svc = new Svc(host))
                    {
                        if (!svc.Write("/data/prospero-sender/bench-request.conf", Encoding.UTF8.GetBytes(kind == 2 ? "read\n" : lab ? "lab\n" : "8\n")))
                            throw new IOException("the receiver did not take the request");
                    }
                    Log(kind == 2 ? "read test: asked for" : lab ? "drive lab: asked for" : "drive test: asked for (8 GB per run)");
                    Thread.Sleep(3000);                 // the app picks the request up within a second and clears the last report
                    Stopwatch clock = Stopwatch.StartNew();
                    bool done = false;
                    while (!done && clock.ElapsedMilliseconds < 1500000)
                    {
                        byte[] data;
                        using (Svc svc = new Svc(host)) data = svc.Read("/data/prospero-sender/bench-report.txt", 0);
                        if (data == null)
                        {
                            if (clock.ElapsedMilliseconds > 20000)
                                throw new IOException("no report appeared. The test is in Prospero Receiver App 0.2 and newer, the lab in 0.5 and newer, the read test in 0.6 and newer: is that the app running on the PS5?");
                        }
                        else
                        {
                            string[] rows = Encoding.UTF8.GetString(data).Split('\n');
                            for (int i = report.Count; i < rows.Length - 1; i++)      // the last piece is empty, or a line still being written
                            {
                                string row = rows[i].TrimEnd('\r');
                                report.Add(row);
                                if (row.Trim() == "done") done = true;
                                else Log("drive test: " + row);
                            }
                        }
                        if (!done) Thread.Sleep(2000);
                    }
                    if (!done) problem = "the test did not finish within 25 minutes";
                }
                catch (Exception testError)
                {
                    problem = testError.Message;
                }
                Post(delegate
                {
                    driveTesting = false;
                    report.Remove("done");
                    if (problem != null) Info("The drive test did not finish: " + problem + (report.Count > 0 ? "\n\n" + string.Join("\n", report.ToArray()) : ""));
                    else Info("PS5 drive test:\n\n" + string.Join("\n", report.ToArray()));
                });
            });
        }

        /// <summary>The meter the graph and the links table show now.</summary>
        Meter MeterFor(Route r)
        {
            return MeterFor(r, graphSent);
        }

        Dictionary<string, int> usbColorSlot = new Dictionary<string, int>();

        Color LinkColorFor(Route r)
        {
            if (r.Wifi) return Theme.LinkColors[4];     // Blue
            if (!r.Lane) return Theme.LinkColors[5];    // Violet (PS5 Ethernet NIC)
            int slot;
            if (!usbColorSlot.TryGetValue(r.Remote, out slot))
            {
                slot = usbColorSlot.Count % 4;          // Red, Orange, Yellow, Green for USB 1..4
                usbColorSlot[r.Remote] = slot;
            }
            return Theme.LinkColors[slot];
        }

        Meter MeterFor(Route r, bool sent)
        {
            Dictionary<string, Meter> set = sent ? sentMeters : meters;
            Meter m;
            if (!set.TryGetValue(r.Remote, out m))
            {
                m = new Meter();
                m.Line.Color = LinkColorFor(r);
                set[r.Remote] = m;
            }
            m.Line.Name = r.Name;
            return m;
        }

        // ---------------------------------------------------------------- Configure dongles

        string lastMtuAlertKey = "";
        string lastUsb2AlertKey = "";

        /// <summary>True when a fast USB Ethernet dongle is capped at USB 2.0 (480 Mbit/s) on the PC.</summary>
        static bool PcOnUsb2(Route r)
        {
            return r.Lane && !r.Usb && r.Up && r.LocalUsb2 && r.Mbit >= 1000;
        }

        void WarnPcUsb2(List<Route> bad)
        {
            if (!Visible || eng.Busy || bad == null || bad.Count == 0) return;
            StringBuilder key = new StringBuilder();
            StringBuilder msg = new StringBuilder();
            msg.AppendLine("USB 2.0 bottleneck detected on the PC side:");
            msg.AppendLine();
            foreach (Route r in bad)
            {
                key.Append(r.Name).Append(':').Append(r.Local).Append(';');
                msg.AppendLine("  - " + r.Name + " (" + r.Local + "): Ethernet is " + (r.Mbit >= 1000 ? (r.Mbit / 1000.0).ToString("0.#") + " Gbps" : r.Mbit + " Mbps") + ", but the PC USB connection is USB 2.0 (480 Mbps / ~40 MB/s max)");
            }
            string k = key.ToString();
            if (k == lastUsb2AlertKey) return;
            lastUsb2AlertKey = k;
            msg.AppendLine();
            msg.AppendLine("Try flipping the USB-C-to-A adapter over, or plug the dongle into a blue/red/USB-C USB 3.0/3.2 port directly on the PC, then press Connect.");
            MessageBox.Show(this, msg.ToString(), "PC USB 2.0 Bottleneck", MessageBoxButtons.OK, MessageBoxIcon.Warning);
        }

        /// <summary>A jumbo lane whose frames reach the PS5 small: the PC port's Jumbo is off, or
        /// Windows' task offload is cutting the frames up.</summary>
        static bool SmallFrames(Route r)
        {
            return r.Lane && r.Mtu > 1500 && r.FrameAvg > 0 && r.FrameAvg < Dongles.SplitFrames;
        }

        /// <summary>True when a USB Ethernet lane's PC MTU doesn't match the PS5's MTU (e.g. PC 1500 vs PS5 9000),
        /// which causes severe packet drops/stalls until Configure dongles aligns them.</summary>
        static bool MtuMismatch(Route r)
        {
            return r.Lane && !r.Usb && r.Up && r.Mtu > 0 && r.LocalMtu > 0 && Math.Abs(r.LocalMtu - r.Mtu) > 64;
        }

        void WarnMtuMismatch(List<Route> bad)
        {
            if (!Visible || eng.Busy || bad == null || bad.Count == 0) return;
            if (!settings.GetBool("mtu_warn_remind", true)) return;
            StringBuilder key = new StringBuilder();
            StringBuilder msg = new StringBuilder();
            bool pcLarger = false;
            foreach (Route r in bad)
            {
                key.Append(r.Name).Append(':').Append(r.LocalMtu).Append('/').Append(r.Mtu).Append(';');
                if (r.LocalMtu > r.Mtu) pcLarger = true;
            }
            string k = key.ToString();
            if (k == lastMtuAlertKey) return;
            lastMtuAlertKey = k;

            string title;
            if (pcLarger)
            {
                title = "MTU Mismatch";
                msg.AppendLine("MTU mismatch: your PC adapter is set to larger frames than the PS5 accepts:");
                msg.AppendLine();
                foreach (Route r in bad)
                    msg.AppendLine("  - " + r.Name + " (" + r.Local + "): 电脑 MTU " + r.LocalMtu + ", PS5 is MTU " + r.Mtu);
                msg.AppendLine();
                msg.AppendLine("Sending jumbo frames to a smaller-MTU receiver can cause packet fragmentation or drops.");
                msg.Append("Run Configure dongles now to match the PC adapter's MTU to the PS5?");
            }
            else
            {
                title = "可选巨型帧";
                msg.AppendLine("PS5 USB 网卡支持巨型帧。");
                msg.AppendLine();
                foreach (Route r in bad)
                    msg.AppendLine("  - " + r.Name + " (" + r.Local + "): 电脑 MTU " + r.LocalMtu + ", PS5 支持 MTU " + r.Mtu);
                msg.AppendLine();
                msg.AppendLine("MTU 1500 可以正常传输。仅当整条链路支持巨型帧时才需要调整。");
                msg.AppendLine();
                msg.Append("现在要配置网卡吗？");
            }

            bool keepReminding;
            bool runConfig = ShowMtuDialog(title, msg.ToString(), out keepReminding);
            if (!keepReminding)
            {
                settings.SetBool("mtu_warn_remind", false);
                settings.Save();
                Log("MTU reminder disabled (re-enable via settings.ini: mtu_warn_remind=1)");
            }
            if (runConfig) ConfigureDongles();
        }

        bool ShowMtuDialog(string title, string message, out bool keepReminding)
        {
            using (Form f = new Form())
            {
                int pad = Theme.S(16);
                int bodyW = Theme.S(460);
                f.Text = title;
                f.FormBorderStyle = FormBorderStyle.FixedDialog;
                f.StartPosition = FormStartPosition.CenterParent;
                f.MinimizeBox = false;
                f.MaximizeBox = false;
                f.ShowInTaskbar = false;
                f.BackColor = Theme.Panel;
                f.ForeColor = Theme.Text;
                f.Font = Theme.Ui;

                Label body = new Label();
                body.Text = message;
                body.AutoSize = true;
                body.MaximumSize = new Size(bodyW, 0);
                body.Location = new Point(pad, pad);
                f.Controls.Add(body);

                Size textSize = TextRenderer.MeasureText(message, Theme.Ui, new Size(bodyW, 0), TextFormatFlags.WordBreak);
                int y = pad + textSize.Height + Theme.S(16);

                CheckBox remind = Theme.MakeCheck("继续提醒", true);
                remind.Location = new Point(pad, y);
                f.Controls.Add(remind);

                y += Theme.S(34);
                Button yes = Theme.MakeButton("配置网卡", true);
                Button no = Theme.MakeButton("稍后", false);
                yes.AutoSize = false;
                no.AutoSize = false;
                yes.Size = new Size(Theme.S(142), Theme.S(28));
                no.Size = new Size(Theme.S(92), Theme.S(28));
                no.Location = new Point(pad + bodyW - no.Width, y);
                yes.Location = new Point(no.Left - Theme.S(8) - yes.Width, y);
                yes.DialogResult = DialogResult.Yes;
                no.DialogResult = DialogResult.No;
                f.AcceptButton = yes;
                f.CancelButton = no;
                f.Controls.Add(yes);
                f.Controls.Add(no);

                f.ClientSize = new Size(bodyW + pad * 2, y + no.Height + pad);
                f.Shown += delegate { Theme.DarkTitle(f); };

                DialogResult res = f.ShowDialog(this);
                keepReminding = remind.Checked;
                return res == DialogResult.Yes;
            }
        }

        // ---------------------------------------------------------------- Safe Connect (0.43)

        static readonly int[] SafeConnectPorts = { SafeConnect.ReceiverFtpPort, SafeConnect.PayloadFtpPort };

        /// <summary>0.43: Safe Connect, as in the Safe Connect 1.1 app: checks over FTP whether the PS5 can
        /// download a system update, then offers to block it, or to remove the block. The FTP server is the
        /// receiver's own (port 2122), else an FTP payload's (2121), at the address typed.</summary>
        void ShowSafeConnect()
        {
            string host = hostBox.Text.Trim();
            IPAddress parsed;
            if (!IPAddress.TryParse(host, out parsed) || parsed.AddressFamily != AddressFamily.InterNetwork)
            {
                Info("Type the PS5's IP address first.");
                return;
            }
            if (!safeBusy) RunSafeConnect(host, SafeConnect.Op.Check);
        }

        void RunSafeConnect(string host, SafeConnect.Op op)
        {
            safeBusy = true;
            safeButton.Enabled = false;
            string wasText = status.Text;
            Color wasColor = status.ForeColor;
            SetStatus(op == SafeConnect.Op.Block ? "Safe Connect: blocking updates..."
                    : op == SafeConnect.Op.Unblock ? "Safe Connect: removing the blocker..." : "Safe Connect: checking...", Theme.Warn);
            Task.Factory.StartNew(delegate
            {
                SafeConnectResult r;
                try { r = SafeConnect.Run(host, SafeConnectPorts, op, Log); }
                catch (Exception e)
                {
                    r = new SafeConnectResult();
                    r.Error = e.Message;
                }
                Post(delegate
                {
                    safeBusy = false;
                    safeButton.Enabled = true;
                    SetStatus(wasText, wasColor);
                    SafeConnectAnswer(host, op, r);
                });
            });
        }

        void SafeConnectAnswer(string host, SafeConnect.Op op, SafeConnectResult r)
        {
            if (!r.Ok)
            {
                Log("Safe Connect: " + r.Error);
                Info("安全连接无法访问 PS5 的 FTP 服务。\n" + r.Error + "\n\n请确认 FTP 服务已启动（接收端端口 " + SafeConnect.ReceiverFtpPort + "，独立 FTP 端口 " + SafeConnect.PayloadFtpPort + "），并填写 PS5 自带有线或无线网卡的 IP 地址。");
                return;
            }
            string verdict = r.NoFolder ? "/update can't be opened over FTP, so nothing could be checked or changed."
                           : r.AllBlocked ? "System updates are BLOCKED." : "System updates are NOT blocked.";
            StringBuilder places = new StringBuilder();
            List<string> logged = new List<string>();
            for (int i = 0; i < r.Paths.Count; i++)
            {
                places.AppendLine("  " + r.Paths[i] + ": " + SafeConnectResult.Text(r.States[i]));
                logged.Add(r.Paths[i] + " " + SafeConnectResult.Text(r.States[i]).ToLowerInvariant());
            }
            Log("Safe Connect (FTP port " + r.Port + "): " + verdict + " " + string.Join(", ", logged.ToArray()));
            string head = verdict + "\n\n" + places.ToString();

            if (op == SafeConnect.Op.Block)
            {
                if (r.AllBlocked) Info("Protected. " + head + "\nA factory reset or a hard crash can empty /update: check again after one.");
                else MessageBox.Show(this, "Not every place could be blocked, so an update may still download.\n\n" + head,
                                     "安全连接", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            if (op == SafeConnect.Op.Unblock)
            {
                Info(r.AllBlocked ? "The blocker could not be removed.\n\n" + head : "Blocker removed. The PS5 can download system updates again.\n\n" + head);
                return;
            }
            if (r.NoFolder)
            {
                Info(head + "\nThe FTP server can't reach /update: try an FTP payload with full access on port " + SafeConnect.PayloadFtpPort + ".");
                return;
            }
            if (r.NeedsBlock)
            {
                string ask = head + "\nBlock updates now? A downloaded update is deleted first, and a folder is put in each place so a " +
                             "download has nowhere to go.\n\nAlso turn off Download Update Files Automatically and Install Update Files " +
                             "Automatically (Settings > System > System Software > System Software Update and Settings).";
                if (MessageBox.Show(this, ask, "安全连接", MessageBoxButtons.YesNo, MessageBoxIcon.Warning) == DialogResult.Yes)
                    RunSafeConnect(host, SafeConnect.Op.Block);
                return;
            }
            string remove = head + "\nRemove the blocker? The PS5 can then download system updates again. Be careful: a system " +
                            "update can remove homebrew support for good.";
            if (MessageBox.Show(this, remove, "安全连接", MessageBoxButtons.YesNo, MessageBoxIcon.Question,
                                MessageBoxDefaultButton.Button2) == DialogResult.Yes)
                RunSafeConnect(host, SafeConnect.Op.Unblock);
        }

        void ConfigureDongles()
        {
            if (eng.Busy)
            {
                Info("A transfer is running. Stop it first: the ports restart and drop their links for a few seconds.");
                return;
            }
            string host = eng.Host, known = lastStatus, wasText = status.Text;
            Color wasColor = status.ForeColor;
            bool onSwitch = netBox.Checked;                                 // 0.43: Jumbo Packet 9014 at most
            SetStatus("正在检查网卡…", Theme.Warn);
            Task.Factory.StartNew(delegate
            {
                int version;
                string line;
                if (host.Length == 0 || !Proto.Status(host, Proto.Port, 2000, out version, out line)) line = known;
                DonglePlan plan = null;
                string error = null;
                try { plan = Dongles.Plan(line, onSwitch); }
                catch (Exception e) { error = e.Message; }
                Post(delegate
                {
                    SetStatus(wasText, wasColor);
                    AskDongles(plan, error);
                });
            });
        }

        void AskDongles(DonglePlan plan, string error)
        {
            if (plan == null)
            {
                Info("The PC's network ports could not be read: " + error);
                return;
            }
            if (plan.Ports.Count == 0)
            {
                Info("未检测到 USB 链路。若通过路由器连接，请在“选项”中开启交换机模式，等 10 秒后重新连接。");
                return;
            }
            StringBuilder text = new StringBuilder();
            text.AppendLine("Configure dongles changes these Windows settings, after one permission prompt:");
            text.AppendLine();
            if (plan.DisableGlobalOffload) text.AppendLine("  - PC-wide task offload (LSO): off (split jumbo frames detected)");
            foreach (DonglePort port in plan.Ports)
            {
                text.AppendLine("  - " + port.Name + " (" + port.Ip + ", " + port.Lane + " lane):");
                text.AppendLine("        Jumbo Packet " + port.Jumbo + " bytes for " + port.Frame + "-byte frames" + (port.WasMtu > 0 ? " (the port's MTU is " + port.WasMtu + " now)" : ""));
                if (port.LaneFrame > 0)
                    text.AppendLine("        (the lane's frames on the PS5 are " + port.LaneFrame + " bytes; \"Dongles on a network switch\" keeps them to " + Dongles.SwitchMaxFrame + ")");
                text.AppendLine("        LSO & RSC off; EEE, power saving & USB Selective Suspend off");
                if (port.MaxBuffers) text.AppendLine("        TX/RX buffers raised to max");
                text.AppendLine("        Flow Control: " + (port.OnSwitch ? "Rx & Tx Enabled (network switch)" : "Disabled (direct cable)"));
                if (port.StaticIp.Length > 0) text.AppendLine("        static IP " + port.StaticIp + "/24 (replaces 169.254 APIPA to stop 5-min drops)");
                if (port.Mac.Length > 0) text.AppendLine("        a new MAC address (it shares one with " + port.Why + ")");
                text.AppendLine("        the port restarted (its link drops for a few seconds)");
            }
            text.AppendLine();
            if (plan.Problems.Count == 0) text.AppendLine("Nothing looks wrong with them right now.");
            else
            {
                text.AppendLine("Found now:");
                foreach (string problem in plan.Problems) text.AppendLine("  - " + problem);
            }
            text.AppendLine();
            text.Append("Go ahead?");
            if (MessageBox.Show(this, text.ToString(), "配置网卡", MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
            bool started;
            try { started = Dongles.Run(plan); }
            catch (Exception e)
            {
                Info("Configure dongles could not start: " + e.Message);
                return;
            }
            if (!started)
            {
                Info("Nothing was changed: Windows did not give permission.");
                return;
            }
            Log("Configure dongles started for " + plan.Ports.Count + " port(s)");
            SetStatus("正在配置网卡…", Theme.Warn);
            Task.Factory.StartNew(delegate
            {
                string report = null;
                for (int i = 0; i < 180 && report == null; i++)                 // up to 90 s
                {
                    Thread.Sleep(500);
                    try
                    {
                        if (File.Exists(Dongles.ReportPath)) report = File.ReadAllText(Dongles.ReportPath).Trim();
                    }
                    catch (Exception) { }
                }
                if (report != null)
                    foreach (string row in report.Split(new char[] { '\r', '\n' }, StringSplitOptions.RemoveEmptyEntries)) Log("dongles: " + row);
                Thread.Sleep(8000);                                             // the ports come back and get their addresses
                Post(delegate
                {
                    Info(report != null ? "Configure dongles finished:\n\n" + report : "Configure dongles gave no report within 90 seconds. Check the ports in Windows.");
                    StartConnect(false, false, false, false);
                });
            });
        }

        // ---------------------------------------------------------------- the 4 Hz refresh

        static void SetCell(ListViewItem item, int column, string text)
        {
            if (item.SubItems[column].Text != text) item.SubItems[column].Text = text;
        }

        void OnTick()
        {
            long stamp = Stopwatch.GetTimestamp();
            bool preparing = eng.Preparing; if (preparing) peakSent = peakWritten = 0;        // 0.46: install prep — show "Preparing", record no dead air
            List<Route> routes;
            lock (eng.Gate) routes = new List<Route>(eng.Routes);
            List<Series> lines = new List<Series>();
            float total = 0, totalWritten = 0, totalSent = 0;
            foreach (Route r in routes)
            {
                for (int kind = 0; kind < 2; kind++)
                {
                    bool sentKind = kind == 1;
                    Meter m = MeterFor(r, sentKind);
                    if (preparing) { m.Clear(); continue; }
                    long counted = sentKind ? Interlocked.Read(ref r.Stat.Sent) : Interlocked.Read(ref r.Stat.Bytes);
                    float rate = m.Push(stamp, counted);
                    Array.Copy(m.Line.Values, 1, m.Line.Values, 0, SpeedGraph.Points - 1);
                    m.Line.Values[SpeedGraph.Points - 1] = rate;
                    m.Line.Now = rate;
                    if (rate > m.Line.Peak) m.Line.Peak = rate;
                    if (sentKind) totalSent += rate; else totalWritten += rate;
                    if (sentKind == graphSent && r.Enabled) lines.Add(m.Line);
                }
            }
            // 0.25: a copy from the PS5 is one more line, the same in both views
            if (!preparing)
            {
                float rate = downloadMeter.Push(stamp, Interlocked.Read(ref downloadBytes));
                Array.Copy(downloadMeter.Line.Values, 1, downloadMeter.Line.Values, 0, SpeedGraph.Points - 1);
                downloadMeter.Line.Values[SpeedGraph.Points - 1] = rate;
                downloadMeter.Line.Now = rate;
                downloadMeter.Line.Name = "From PS5";
                downloadMeter.Line.Color = Color.FromArgb(120, 220, 160);
                if (rate > downloadMeter.Line.Peak) downloadMeter.Line.Peak = rate;
                if (rate > 0.05f)
                {
                    lines.Add(downloadMeter.Line);
                    totalWritten += rate;
                    totalSent += rate;
                }
            }
            else downloadMeter.Clear();
            if (totalWritten > peakWritten) peakWritten = totalWritten;
            if (totalSent > peakSent) peakSent = totalSent;
            total = graphSent ? totalSent : totalWritten;
            graph.Lines = lines;
            graph.TotalNow = total;
            graph.TotalPeak = graphSent ? peakSent : peakWritten;
            graph.Mode = (ps5Busy && !eng.Busy) ? "从 PS5 接收"
                       : graphSent ? "电脑发送" : "写入 PS5 硬盘";
            graph.Preparing = preparing;
            bool hasDongle = false;
            foreach (Route r in routes) if (r.Lane && r.Up) { hasDongle = true; break; }
            if (hasDongle || eng.Busy || preparing) searchLinksUntil = DateTime.MinValue;
            bool searching = !preparing && !eng.Busy && !hasDongle && (searchingConnect || (connected && DateTime.Now < searchLinksUntil));
            if (connected && !working && !eng.Busy && !hasDongle && DateTime.Now < searchLinksUntil && DateTime.Now >= nextSearchPoll)
            {
                nextSearchPoll = DateTime.Now.AddMilliseconds(1500);
                StartConnect(false, false, false, true);
            }
            graph.Overlay = searching ? "Searching for links" : "";
            graph.OverlaySub = "";

            Job current = null;
            List<Job> jobs;
            lock (eng.Gate) jobs = new List<Job>(eng.Jobs);
            foreach (Job j in jobs)
                if (j.State == "Sending" || j.State == "Scanning" || j.State == "Preparing" || j.State == "Receiving") current = j;
            long activeBytes = current != null
                ? (graphSent ? Interlocked.Read(ref current.SentBytes) : Interlocked.Read(ref current.DoneBytes))
                : 0;
            if (current != avgJob || graphSent != avgSentMode)
            {
                avgJob = current;
                avgSentMode = graphSent;
                avgSince = DateTime.MinValue;
                avgBaseBytes = activeBytes;
                wasPreparing = preparing;
            }
            if (preparing)
            {
                wasPreparing = true;
                avgSince = DateTime.MinValue;
                avgBaseBytes = activeBytes;
                graph.Average = 0;
            }
            else if (wasPreparing)
            {
                wasPreparing = false;
                avgSince = DateTime.MinValue;
                avgBaseBytes = activeBytes;
            }
            if (preparing || searching) graph.Caption = "";
            else if (current != null && (current.State == "Sending" || current.State == "Receiving"))
            {
                if (avgSince == DateTime.MinValue)
                {
                    if (activeBytes > avgBaseBytes)
                    {
                        avgSince = DateTime.Now;
                        avgBaseBytes = activeBytes;
                    }
                    graph.Average = 0;
                }
                else
                {
                    double seconds = (DateTime.Now - avgSince).TotalSeconds;
                    long avgDone = Math.Max(0, activeBytes - avgBaseBytes);
                    graph.Average = seconds > 0.5 ? (float)(avgDone / 1048576.0 / seconds) : 0;
                }
                long done = Interlocked.Read(ref current.DoneBytes), all = Interlocked.Read(ref current.TotalBytes);
                double left = total > 1 ? (all - done) / 1048576.0 / total : double.NaN;
                // 0.25: handed to the links and not written yet: the PS5 holds it in memory (plus what is on the wire)
                long held = Math.Max(0, Interlocked.Read(ref current.SentBytes) - done);
                graph.Caption = string.Format("{0}:  {1} of {2},  {3} left", current.Name, Theme.Size(done), Theme.Size(all), Theme.Time(left)) +
                                (held >= 64L * 1024 * 1024 ? ",  " + Theme.Size(held) + " in the PS5's memory" : "");
            }
            else if (current != null && current.State == "Preparing") graph.Caption = "Waiting for the PS5 to finish clearing deleted files before sending " + current.Name + "...";
            else if (current != null) graph.Caption = "Reading the folder list of " + current.Name + "...";
            else graph.Caption = connected ? "空闲。将文件拖到右侧 PS5 窗口，或复制后粘贴。" : "";
            graph.PreparingName = preparing && current != null ? current.Name : "";
            graph.Invalidate();

            double linkRate = 0;
            long linkBytes = 0;
            foreach (ListViewItem item in linkList.Items)
            {
                Route r = item.Tag as Route;
                if (r == null) continue;
                Meter m = MeterFor(r);
                int open = Thread.VolatileRead(ref r.Stat.Connections);
                SetCell(item, 4, open > 0 ? open + " / " + r.Threads : r.Threads.ToString());
                SetCell(item, 5, m.Line.Now.ToString("0.0") + " MB/s");
                SetCell(item, 6, m.Line.Peak >= 0.05f ? m.Line.Peak.ToString("0") + " MB/s" : "");
                long sent = Interlocked.Read(ref r.Stat.Bytes);
                linkRate += m.Line.Now;
                linkBytes += sent;
                SetCell(item, 7, Theme.Size(sent));
                string state = !r.Up ? "无响应" : open > 0 ? (ps5Busy && !eng.Busy ? "接收中" : "发送中") : "就绪";
                if (r.Mbit > 0) state += ", " + (r.Mbit >= 1000 ? (r.Mbit / 1000.0).ToString("0.#") + " Gbit/s line" : r.Mbit + " Mbit/s line");
                if (r.State.Length > 0 && r.Mbit == 0) state += ", " + r.State;
                bool mismatch = MtuMismatch(r);
                bool mtuOver = mismatch && r.LocalMtu > r.Mtu;
                bool pcUsb2 = PcOnUsb2(r);
                bool small = SmallFrames(r);
                if (mtuOver) state = "MTU mismatch (PC " + r.LocalMtu + " > PS5 " + r.Mtu + "): press Configure dongles";
                else if (pcUsb2) state = "PC USB 2.0 (480M cap — flip USB-C adapter or move to USB 3 port)";
                else if (small) state = "small frames (" + r.FrameAvg + " of " + r.Mtu + " bytes): press Configure dongles";
                else
                {
                    if (mismatch) state += ", " + r.LocalMtu + "-byte frames (Jumbo " + r.Mtu + " available)";
                    else if (r.Mtu > 0) state += ", " + r.Mtu + "-byte frames";
                    if (r.LocalUsb.Length > 0) state += ", PC " + r.LocalUsb;
                }
                SetCell(item, 8, state.Split(',')[0]);
                item.ToolTipText = r.LocalModel + "  " + r.Local + " → " + r.Remote + "  ·  " + r.Kind + "  ·  " + state;
                Color stateColor = (mtuOver || pcUsb2 || small) ? Theme.Warn : !r.Up ? Theme.Bad : Theme.Text;
                if (item.SubItems[8].ForeColor != stateColor) item.SubItems[8].ForeColor = stateColor;
            }
            linkTotals.Text = "合计  " + linkRate.ToString("0.0") + " MB/s    累计  " + Theme.Size(linkBytes);
            SyncQueue(jobs);
            // Pause the /dev/nvme1 SMART admin ioctl during active PS5->PC O_DIRECT reads, and poll
            // every 15s when idle (temperatures/free space don't need 5s NVMe ioctls).
            if (connected && !ps5Busy && DateTime.Now >= nextHealthPoll)
            {
                nextHealthPoll = DateTime.Now.AddSeconds(15);
                PollTelemetry(eng.Host);
            }
            bool unfinished = false;
            foreach (Job j in jobs) if (!j.Finished) unfinished = true;
            if (!unfinished && eng.Paused) eng.Paused = false;
            if (pauseButton.Enabled != unfinished) pauseButton.Enabled = unfinished;
            string pauseText = eng.Paused ? "继续" : "暂停";
            if (pauseButton.Text != pauseText) pauseButton.Text = pauseText;
            Color pauseBorder = eng.Paused ? Theme.Warn : Theme.Border;
            if (pauseButton.FlatAppearance.BorderColor != pauseBorder) pauseButton.FlatAppearance.BorderColor = pauseBorder;
            if (cancelButton.Enabled != unfinished) cancelButton.Enabled = unfinished;
            if (cancelAllButton.Enabled != unfinished) cancelAllButton.Enabled = unfinished;
        }

        void SyncQueue(List<Job> jobs)
        {
            bool same = queueList.Items.Count == jobs.Count;
            for (int i = 0; same && i < jobs.Count; i++) same = object.ReferenceEquals(queueList.Items[i].Tag, jobs[i]);
            if (!same)
            {
                queueList.BeginUpdate();
                queueList.Items.Clear();
                foreach (Job j in jobs)
                {
                    ListViewItem item = new ListViewItem(j.Name);
                    item.Tag = j;
                    item.UseItemStyleForSubItems = false;
                    for (int i = 0; i < 4; i++) item.SubItems.Add("");
                    item.SubItems[1].Text = j.RemoteDir;
                    queueList.Items.Add(item);
                }
                queueList.EndUpdate();
            }
            foreach (ListViewItem item in queueList.Items)
            {
                Job j = (Job)item.Tag;
                long done = Interlocked.Read(ref j.DoneBytes), all = Interlocked.Read(ref j.TotalBytes);
                SetCell(item, 2, j.State == "Queued" || j.State == "Scanning" ? "" : Theme.Size(all));
                string progress = "";
                if (j.State == "Sending" || j.State == "Receiving" || j.Finished)
                    progress = (all > 0 ? (int)(done * 100 / all) : (j.State == "Done" ? 100 : 0)) + "%   " + j.FilesDone + " / " + j.Files + " 个文件";
                SetCell(item, 3, progress);
                string state = j.State;
                if (j.State == "Sending") state = "Sending over " + j.LinksUsed;
                else if (j.State == "Receiving") state = "Copying from the PS5 over " + j.LinksUsed;
                else if (j.State == "Preparing") state = "Waiting for the PS5 to finish clearing deleted files";
                else if (j.State == "Done") state = "完成，用时 " + Theme.Time(j.Seconds) + ", " + (j.DoneBytes / 1048576.0 / Math.Max(j.Seconds, 0.001)).ToString("0") + " MB/s" + (j.Error.Length > 0 ? " (" + j.Error + ")" : "");
                else if (j.State == "Failed") state = "失败：" + j.Error;
                else if (j.State == "Stopped") state = done > 0 ? "Cancelled at " + (all > 0 ? done * 100 / all : 0) + (j.Download ? "% (what had arrived stays on the PC)" : "% (what had arrived stays on the PS5)") : "Cancelled";
                SetCell(item, 4, state == "Queued" ? "等待中" : state == "Sending" ? "发送中" : state == "Receiving" ? "接收中" : state == "Scanning" ? "扫描中" : state == "Preparing" ? "准备中" : state == "Done" ? "已完成" : state == "Failed" ? "失败" : state == "Cancelled" ? "已取消" : state == "Paused" ? "已暂停" : state);
                Color color = j.State == "Failed" ? Theme.Bad : j.State == "Done" ? (j.Error.Length > 0 ? Theme.Warn : Theme.Good) : Theme.Text;
                if (item.SubItems[4].ForeColor != color) item.SubItems[4].ForeColor = color;
            }
        }

        void JobFinished(Job job)
        {
            Post(delegate
            {
                if (remote.Current != null && (remote.Current == job.RemoteDir || job.RemoteDir.StartsWith(remote.Current))) remote.Reload();
                if (job.LinkTest)       // 0.41: nothing was sent to keep
                {
                    if (job.State == "Done") Notify("Link ceiling test done", job.Note + ". The log has it link by link.", false);
                    else if (job.State == "Failed") Notify("Link ceiling test failed", job.Error, true);
                }
                else if (job.State == "Done" && job.StreamInstalled)
                {
                    string speed = (job.DoneBytes / 1048576.0 / Math.Max(job.Seconds, 0.001)).ToString("0") + " MB/s";
                    Notify(job.Name + " is installed",
                           Theme.Size(job.DoneBytes) + " streamed directly into PS5 in " + Theme.Time(job.Seconds) + " (" + speed + "). It's on the PS5's home screen.", false);
                }
                else if (job.State == "Done" && job.InstallTo != null && (job.Errors > 0 || job.DoneBytes == 0))
                {
                    // 0.35: nothing (or not all) was sent: no install, or Sony is asked for whatever an earlier send left there
                    Log("install: not asked for: " + (job.DoneBytes == 0 ? "nothing was sent" : job.Errors + " file(s) couldn't be read on this PC") +
                        " (the log line above says why)");
                    Notify("Not installed: " + job.Name, job.DoneBytes == 0 ? "Nothing was sent: this PC couldn't read the pkg. Press F5, pick it again and retry."
                                                                             : "Part of the send couldn't be read on this PC, so nothing was installed.", true);
                }
                else if (job.State == "Done" && job.InstallTo != null)
                {
                    StartInstall(job);
                }
                else if (job.State == "Done")
                {
                    string speed = (job.DoneBytes / 1048576.0 / Math.Max(job.Seconds, 0.001)).ToString("0") + " MB/s";
                    Notify(job.Name + " is on your PS5",
                           Theme.Size(job.DoneBytes) + " in " + Theme.Time(job.Seconds) + ", " + speed + " on average, to " + job.RemoteDir +
                           (job.Error.Length > 0 ? ". " + job.Error : ""), job.Error.Length > 0);
                }
                else if (job.State == "Failed")
                {
                    Notify("Transfer failed: " + job.Name, job.Error, true);
                }
            });
        }

        // ---------------------------------------------------------------- 0.33: installing pkgs

        readonly object installGate = new object();     // one install at a time, as Sony's installer works

        void InstallPkgs(FilePane pane, bool m2)
        {
            if (!pane.PkgsPicked())
            {
                Info("Pick one or more .pkg or .fpkg files to install.");
                return;
            }
            if (!connected)
            {
                Info("请先连接 PS5。");
                return;
            }
            if (eng.ReceiverVersion < Proto.FastInstallVersion)
            {
                Info("Installing needs Prospero Receiver App 0.15 or newer (receiver " + Proto.FastInstallVersion +
                     "). The PS5 is running receiver " + eng.ReceiverVersion + ": start the newer app on the PS5, then press Connect.");
                return;
            }
            string folder = m2 ? Installer.M2Dir : Installer.InternalDir;
            string[] paths = pane.SelectedPaths();
            Log("install: sending " + (paths.Length == 1 ? Path.GetFileName(paths[0]) : paths.Length + " pkgs") + " to " + folder +
                (m2 ? " (the M.2)" : " (the internal drive)") + ", then installing " + (paths.Length == 1 ? "it" : "them"));
            eng.Enqueue(paths, folder, m2 ? "m2" : "internal");
        }

        void StartInstall(Job job)
        {
            string host = eng.Host;
            string[] names = new string[job.Sources.Length];
            for (int i = 0; i < names.Length; i++)
            {
                names[i] = Path.GetFileName(job.Sources[i].TrimEnd('\\', '/'));
                if (Installer.IsPkg(names[i])) names[i] = Installer.SafePkgName(names[i]);   // 0.37: as Engine.Scan sent it
            }
            bool m2 = job.InstallTo == "m2";
            string folder = job.RemoteDir;
            Log("install: " + job.Name + " is on the PS5 (" + Theme.Size(job.DoneBytes) + " in " + Theme.Time(job.Seconds) + "): asking Sony's installer");
            Task.Factory.StartNew(delegate
            {
                lock (installGate)
                {
                    Installer.Run(host, folder, names, m2, eng.InstallLocFlip, Log,
                                  delegate(string title, string text, bool problem) { Post(delegate { Notify(title, text, problem); }); });
                }
                Post(delegate { if (remote.Current != null && remote.Current.StartsWith(folder)) remote.Reload(); });
            });
        }

        /// <summary>A Windows notification, a sound and a flashing taskbar button for a transfer
        /// that ended on its own (not one that was cancelled).</summary>
        void Notify(string title, string text, bool problem)
        {
            if (!notifyBox.Checked) return;
            try
            {
                if (text.Length > 250) text = text.Substring(0, 250);
                if (title.Length > 60) title = title.Substring(0, 60);
                tray.ShowBalloonTip(8000, title, text.Length > 0 ? text : title, problem ? ToolTipIcon.Warning : ToolTipIcon.Info);
                if (problem) System.Media.SystemSounds.Exclamation.Play(); else System.Media.SystemSounds.Asterisk.Play();
                if (Form.ActiveForm != this) FlashWindow(Handle, true);
            }
            catch (Exception) { }
        }

        /// <summary>Cancels the selected transfers, or with none selected the one running now
        /// (else the next queued). all: every transfer that hasn't finished.</summary>
        void CancelJobs(bool all)
        {
            List<Job> targets = new List<Job>();
            List<Job> jobs;
            lock (eng.Gate) jobs = new List<Job>(eng.Jobs);
            if (!all)
            {
                foreach (ListViewItem item in queueList.SelectedItems)
                {
                    Job j = item.Tag as Job;
                    if (j != null && !j.Finished) targets.Add(j);
                }
                if (targets.Count == 0)
                    foreach (Job j in jobs)
                        if (j.State == "Sending" || j.State == "Scanning") { targets.Add(j); break; }
                if (targets.Count == 0)
                    foreach (Job j in jobs)
                        if (!j.Finished) { targets.Add(j); break; }
            }
            else
            {
                foreach (Job j in jobs)
                    if (!j.Finished) targets.Add(j);
            }
            foreach (Job j in targets)
            {
                j.Cancel.Cancel();
                Log("cancelled: " + j.Name);
            }
        }

        void ShowPayloads()
        {
            if (payloads == null || payloads.IsDisposed)
            {
                payloads = new PayloadsForm(settings,
                    delegate { return hostBox.Text.Trim(); },
                    delegate
                    {
                        int loaderPort;
                        return int.TryParse(loaderBox.Text.Trim(), out loaderPort) && loaderPort >= 1 && loaderPort <= 65535 ? loaderPort : Proto.LoaderPort;
                    },
                    Log);
            }
            if (!payloads.Visible) payloads.Show(this);
            payloads.Activate();
        }

        // ---------------------------------------------------------------- file commands

        void Upload(string[] paths, string remoteDir)
        {
            if (paths == null || paths.Length == 0) return;
            if (!connected)
            {
                Info("请先连接 PS5。");
                return;
            }
            if (remoteDir == null)
            {
                Info("Open a drive or folder on the PS5 side first: that is where the files go.");
                return;
            }
            eng.Enqueue(paths, remoteDir);
        }

        void OnCommand(FilePane pane, string command)
        {
            bool onPs5 = pane.Source.Remote;
            List<Entry> picked = pane.Selected();
            if (command == "send")
            {
                Upload(pane.SelectedPaths(), remote.Current);
            }
            else if (command == "install" || command == "installm2")
            {
                InstallPkgs(pane, command == "installm2");
            }
            else if (command == "sendpc")
            {
                if (picked.Count == 0 || !NeedsReceiver86("Copying from the PS5 to the PC")) return;
                if (local.Current == null)
                {
                    Info("Open a folder on the PC side first: that is where the files go.");
                    return;
                }
                Download(local, pane.SelectedPaths(), local.Current);
            }
            else if (command == "undo")
            {
                Undo();
            }
            else if (command == "copy" || command == "cut")
            {
                if (picked.Count == 0) return;
                clip = pane.SelectedPaths();
                clipRemote = onPs5;
                clipCut = command == "cut";
                if (!onPs5)
                {
                    try
                    {
                        System.Collections.Specialized.StringCollection files = new System.Collections.Specialized.StringCollection();
                        files.AddRange(clip);
                        Clipboard.SetFileDropList(files);
                    }
                    catch (Exception) { }
                }
                Log(picked.Count + (picked.Count == 1 ? " 项" : " 项") + (clipCut ? " cut: Paste moves " + (picked.Count == 1 ? "it" : "them") : " copied"));
            }
            else if (command == "paste")
            {
                bool move = clipCut && clip != null;
                bool busy = ps5Busy;
                if (onPs5)
                {
                    string[] sources = clip != null && !clipRemote ? clip : null;
                    if (clip != null && clipRemote)
                    {
                        if (!NeedsReceiver86(move ? "Moving from one PS5 folder to another" : "Copying from one PS5 folder to another")) return;
                        if (pane.Current == null)
                        {
                            Info("Open a folder on the PS5 side first: that is where the " + (move ? "items go." : "copy goes."));
                            return;
                        }
                        CopyOnPs5(pane, clip, pane.Current, move);
                        if (move && !busy) ForgetClip();
                        return;
                    }
                    try
                    {
                        if (sources == null && Clipboard.ContainsFileDropList())
                        {
                            System.Collections.Specialized.StringCollection files = Clipboard.GetFileDropList();
                            sources = new string[files.Count];
                            files.CopyTo(sources, 0);
                        }
                    }
                    catch (Exception) { }
                    if (sources != null)
                    {
                        Upload(sources, pane.Current);
                        if (move) Log("cut on the PC, pasted on the PS5: sent as a copy. A send never deletes the PC's files; delete them once the send is done.");
                    }
                }
                else if (clip != null && clipRemote)
                {
                    if (!NeedsReceiver86(move ? "Moving from the PS5 to the PC" : "Copying from the PS5 to the PC")) return;
                    if (pane.Current == null)
                    {
                        Info("Open a folder on the PC side first: that is where the files go.");
                        return;
                    }
                    Download(pane, clip, pane.Current, move);
                    if (move && !busy) ForgetClip();
                }
                else
                {
                    string[] sources = clip;
                    try
                    {
                        if (sources == null && Clipboard.ContainsFileDropList())
                        {
                            System.Collections.Specialized.StringCollection files = Clipboard.GetFileDropList();
                            sources = new string[files.Count];
                            files.CopyTo(sources, 0);
                        }
                    }
                    catch (Exception) { }
                    if (sources == null || sources.Length == 0) return;
                    if (pane.Current == null)
                    {
                        Info("Open a folder on the PC side first: that is where the files go.");
                        return;
                    }
                    LocalPaste(pane, sources, pane.Current, move);
                    if (move) ForgetClip();
                }
            }
            else if (command == "newfolder")
            {
                if (pane.Current == null) return;
                string name = Prompt("新建文件夹", "Folder name", "新建文件夹");
                if (name == null) return;
                string path = pane.Source.Combine(pane.Current, name);
                if (!onPs5)
                {
                    try
                    {
                        bool wasThere = Directory.Exists(path);
                        Directory.CreateDirectory(path);
                        if (!wasThere)
                        {
                            UndoStep made = new UndoStep();
                            made.What = "new folder " + name;
                            made.Made.Add(path);
                            PushUndo(made);
                        }
                    }
                    catch (Exception e) { Info("The folder could not be made: " + e.Message); }
                    pane.Reload();
                    return;
                }
                string host = eng.Host;
                Task.Factory.StartNew(delegate
                {
                    string error = null;
                    try
                    {
                        if (!Proto.MakeFolder(host, path)) error = "the PS5 refused (is the drive read-only?)";
                    }
                    catch (Exception e) { error = e.Message; }
                    Post(delegate
                    {
                        if (error != null) Info("The folder could not be made on the PS5: " + error);
                        pane.Reload();
                    });
                });
            }
            else if (command == "rename")
            {
                if (picked.Count != 1) return;
                if (onPs5)
                {
                    if (pane.Current == null || !NeedsReceiver86("Renaming on the PS5")) return;
                    string newName = Prompt("重命名", "New name", picked[0].Name);
                    if (newName == null || newName == picked[0].Name) return;
                    if (newName.Trim().Length == 0 || newName.IndexOf('/') >= 0)
                    {
                        Info("A name can't be empty or hold a slash.");
                        return;
                    }
                    string fromPath = picked[0].Path, toPath = pane.Source.Combine(pane.Current, newName), renameHost = eng.Host;
                    Task.Factory.StartNew(delegate
                    {
                        string problem = null;
                        try
                        {
                            using (Svc svc = new Svc(renameHost))
                            {
                                int result = svc.Rename(fromPath, toPath);
                                if (result != 0) problem = Svc.Why(result);
                            }
                        }
                        catch (Exception renameError) { problem = renameError.Message; }
                        Post(delegate
                        {
                            if (problem != null) Info("It could not be renamed on the PS5: " + problem);
                            else
                            {
                                Log("renamed " + fromPath + " to " + toPath + " on the PS5");
                                UndoStep renamed = new UndoStep();
                                renamed.Ps5 = true;
                                renamed.What = "rename " + Ps5Name(fromPath) + " on the PS5";
                                renamed.Moves.Add(new string[] { fromPath, toPath });
                                PushUndo(renamed);
                            }
                            pane.Reload();
                        });
                    });
                    return;
                }
                string name = Prompt("重命名", "New name", picked[0].Name);
                if (name == null || name == picked[0].Name) return;
                try
                {
                    string target = Path.Combine(Path.GetDirectoryName(picked[0].Path), name);
                    if (picked[0].IsDir) Directory.Move(picked[0].Path, target); else File.Move(picked[0].Path, target);
                    UndoStep renamed = new UndoStep();
                    renamed.What = "rename " + picked[0].Name;
                    renamed.Moves.Add(new string[] { picked[0].Path, target });
                    PushUndo(renamed);
                }
                catch (Exception e) { Info("It could not be renamed: " + e.Message); }
                pane.Reload();
            }
            else if (command == "delete")
            {
                if (picked.Count == 0 || pane.Current == null) return;
                string what = picked.Count == 1 ? "\"" + picked[0].Name + "\"" : picked.Count + " 项";
                string ask = onPs5
                    ? "Delete " + what + " from the PS5? This cannot be undone."
                    : "Move " + what + " to the Recycle Bin?";
                if (MessageBox.Show(this, ask, Proto.AppName, MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) != DialogResult.Yes) return;
                if (onPs5) DeleteOnPs5(pane, picked); else DeleteLocal(pane, picked);
            }
        }

        // ---------------------------------------------------------------- 0.20: PS5 file operations (receiver 86)

        bool ps5Busy;       // one PS5 copy or download at a time (set and cleared on the window's thread)
        volatile bool ps5Cancel;    // 0.21: Cancel PS5 copy was pressed

        void SetPs5Busy(bool on)
        {
            ps5Busy = on;
            if (on) ps5Cancel = false;
            ps5CancelButton.Enabled = on;
        }

        // ---- 0.21: Undo (Ctrl+Z): the last rename, move, copy or new folder of either side
        class UndoStep
        {
            public string What;
            public bool Ps5;
            public List<string[]> Moves = new List<string[]>();     // { where it was, where it is now }
            public List<string> Made = new List<string>();          // copies and new folders
        }

        readonly List<UndoStep> undoSteps = new List<UndoStep>();

        /// <summary>Called on the window's thread once an operation is over.</summary>
        void PushUndo(UndoStep step)
        {
            if (step == null || (step.Moves.Count == 0 && step.Made.Count == 0)) return;
            undoSteps.Add(step);
            if (undoSteps.Count > 50) undoSteps.RemoveAt(0);
        }

        void Undo()
        {
            if (undoSteps.Count == 0)
            {
                Log("nothing to undo (Undo covers renames, moves, copies and new folders made in this window)");
                return;
            }
            UndoStep step = undoSteps[undoSteps.Count - 1];
            if (step.Ps5)
            {
                if (!NeedsReceiver86("Undo on the PS5")) return;
                if (ps5Busy)
                {
                    Info("A PS5 copy or download is going. Wait for it to finish, then undo.");
                    return;
                }
                if (step.Made.Count > 0 && MessageBox.Show(this, "Undo \"" + step.What + "\"?\n\nThis deletes " + step.Made.Count + (step.Made.Count == 1 ? " 项" : " 项") +
                    " from the PS5 that the step made. That cannot be undone.", Proto.AppName, MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) != DialogResult.Yes) return;
                undoSteps.RemoveAt(undoSteps.Count - 1);
                UndoOnPs5(step);
            }
            else
            {
                undoSteps.RemoveAt(undoSteps.Count - 1);
                UndoLocal(step);
            }
        }

        void UndoLocal(UndoStep step)
        {
            Thread worker = new Thread(delegate()
            {
                List<string> problems = new List<string>();
                try
                {
                    for (int i = step.Moves.Count - 1; i >= 0; i--)
                    {
                        string was = step.Moves[i][0], now = step.Moves[i][1];
                        try
                        {
                            if (Directory.Exists(now)) ShellFiles.CopyOrMoveDirectory(now, was, true);
                            else if (File.Exists(now)) ShellFiles.CopyOrMoveFile(now, was, true);
                            else problems.Add(Path.GetFileName(now) + ": it is no longer there");
                        }
                        catch (OperationCanceledException) { throw; }
                        catch (Exception error) { problems.Add(Path.GetFileName(now) + ": " + error.Message); }
                    }
                    foreach (string made in step.Made)
                    {
                        try
                        {
                            if (Directory.Exists(made))
                                ShellFiles.Recycle(made);
                            else if (File.Exists(made))
                                ShellFiles.Recycle(made);
                        }
                        catch (Exception error) { problems.Add(Path.GetFileName(made) + ": " + error.Message); }
                    }
                }
                catch (OperationCanceledException) { problems.Add("stopped part-way"); }
                Log("undone: " + step.What + (step.Made.Count > 0 ? " (what it made is in the Recycle Bin)" : ""));
                Post(delegate
                {
                    if (problems.Count > 0) Info("Not everything could be undone:\n\n" + string.Join("\n", problems.ToArray()));
                    local.Reload();
                });
            });
            worker.SetApartmentState(ApartmentState.STA);
            worker.IsBackground = true;
            worker.Start();
        }

        void UndoOnPs5(UndoStep step)
        {
            SetPs5Busy(true);
            string host = eng.Host;
            Task.Factory.StartNew(delegate
            {
                List<string> problems = new List<string>();
                try
                {
                    using (Svc svc = new Svc(host))
                    {
                        for (int i = step.Moves.Count - 1; i >= 0; i--)
                        {
                            string was = step.Moves[i][0], now = step.Moves[i][1], name = Ps5Name(now);
                            int back = svc.Rename(now, was);
                            if (back == 0) continue;
                            if (back != 18)
                            {
                                problems.Add(name + ": " + Svc.Why(back));
                                continue;
                            }
                            // it went to another drive: copied back, then removed there
                            long files, bytes;
                            int started = svc.CopyStart(now, was, out files, out bytes);
                            if (started != 0)
                            {
                                problems.Add(name + ": " + Svc.Why(started));
                                continue;
                            }
                            int state = 1, error = 0;
                            while (state == 1)
                            {
                                Thread.Sleep(500);
                                long doneFiles, totalFiles, done, total;
                                state = svc.CopyStat(ps5Cancel, out error, out doneFiles, out totalFiles, out done, out total);
                            }
                            if (state != 2)
                            {
                                problems.Add(name + ": " + (state == 4 ? "cancelled" : Svc.Why(error)));
                                continue;
                            }
                            long gone, goneBytes;
                            string why;
                            if (svc.Delete(now, out gone, out goneBytes, out why) == 0)
                                problems.Add(name + ": copied back, but the one on the other drive could not be removed (" + (why.Length > 0 ? why : "refused") + ")");
                        }
                        foreach (string made in step.Made)
                        {
                            long gone, goneBytes;
                            string why;
                            if (svc.Delete(made, out gone, out goneBytes, out why) == 0)
                                problems.Add(Ps5Name(made) + ": " + (why.Length > 0 ? why : "not deleted"));
                        }
                    }
                }
                catch (Exception undoError)
                {
                    problems.Add(undoError.Message);
                }
                Log("undone on the PS5: " + step.What);
                Post(delegate
                {
                    SetPs5Busy(false);
                    if (problems.Count > 0) Info("Not everything could be undone on the PS5:\n\n" + string.Join("\n", problems.ToArray()));
                    remote.Reload();
                });
            });
        }

        bool NeedsReceiver86(string what)
        {
            if (!connected)
            {
                Info("请先连接 PS5。");
                return false;
            }
            if (eng.ReceiverVersion >= 86) return true;
            Info(what + " needs receiver 86. The PS5 is running receiver " + eng.ReceiverVersion +
                 ": start \"Prospero Receiver App\" on the PS5, which carries receiver 86.");
            return false;
        }

        static string Ps5Name(string path)
        {
            string p = path.TrimEnd('/');
            int slash = p.LastIndexOf('/');
            return slash >= 0 ? p.Substring(slash + 1) : p;
        }

        static string Ps5Parent(string path)
        {
            string p = path.TrimEnd('/');
            int slash = p.LastIndexOf('/');
            return slash > 0 ? p.Substring(0, slash) : "/";
        }

        static string CopyName(string name)
        {
            int dot = name.LastIndexOf('.');
            return dot > 0 ? name.Substring(0, dot) + " - copy" + name.Substring(dot) : name + " - copy";
        }

        /// <summary>A PS5 name as a Windows file name: the characters Windows doesn't take become _.</summary>
        static string SafeName(string name)
        {
            StringBuilder b = new StringBuilder(name.Length);
            foreach (char c in name) b.Append(c < 32 || "\\/:*?\"<>|".IndexOf(c) >= 0 ? '_' : c);
            string safe = b.ToString().TrimEnd(' ', '.');
            return safe.Length > 0 ? safe : "_";
        }

        static string Rate(long bytes, long ms)
        {
            return ms > 0 ? (bytes / 1048576.0 / (ms / 1000.0)).ToString("0") + " MB/s" : "0 MB/s";
        }

        /// <summary>Copies PS5 items into a PS5 folder, on the PS5 itself: the data never crosses the links.</summary>
        void CopyOnPs5(FilePane pane, string[] sources, string folder)
        {
            CopyOnPs5(pane, sources, folder, false);
        }

        void ForgetClip()
        {
            clip = null;
            clipCut = false;
        }

        /// <summary>0.21: move = Cut and Paste. On one drive that is a rename; to another drive the PS5
        /// copies the item and the original is deleted once the copy is whole.</summary>
        void CopyOnPs5(FilePane pane, string[] sources, string folder, bool move)
        {
            if (ps5Busy)
            {
                Info("A PS5 copy or download is already going. Wait for it to finish.");
                return;
            }
            SetPs5Busy(true);
            string host = eng.Host;
            FileSource ps5 = pane.Source;
            UndoStep step = new UndoStep();
            step.Ps5 = true;
            step.What = (move ? "move " : "copy ") + (sources.Length == 1 ? Ps5Name(sources[0]) : sources.Length + " 项") + " on the PS5";
            Task.Factory.StartNew(delegate
            {
                List<string> problems = new List<string>();
                try
                {
                    using (Svc svc = new Svc(host))
                    {
                        foreach (string source in sources)
                        {
                            if (ps5Cancel)
                            {
                                problems.Add("cancelled: the rest was left where it was");
                                break;
                            }
                            string name = Ps5Name(source);
                            string target = ps5.Combine(folder, name);
                            if (target.TrimEnd('/') == source.TrimEnd('/'))
                            {
                                if (move) continue;         // cut and pasted where it already is
                                target = ps5.Combine(folder, CopyName(name));
                            }
                            if (move)
                            {
                                int moved = svc.Rename(source, target);
                                if (moved == 0)
                                {
                                    Log("moved " + source + " to " + target + " on the PS5");
                                    step.Moves.Add(new string[] { source, target });
                                    continue;
                                }
                                if (moved != 18)            // 18: another drive, so copy and then delete
                                {
                                    problems.Add(name + ": " + Svc.Why(moved));
                                    continue;
                                }
                            }
                            long files, bytes;
                            int started = svc.CopyStart(source, target, out files, out bytes);
                            if (started != 0)
                            {
                                problems.Add(name + ": " + Svc.Why(started));
                                continue;
                            }
                            Log("copying " + source + " to " + target + " on the PS5 (" + files + (files == 1 ? " file, " : " files, ") + Theme.Size(bytes) + ")");
                            Stopwatch clock = Stopwatch.StartNew();
                            long said = 0;
                            while (true)
                            {
                                Thread.Sleep(500);
                                int error;
                                long doneFiles, totalFiles, done, total;
                                int state = svc.CopyStat(ps5Cancel, out error, out doneFiles, out totalFiles, out done, out total);
                                if (state == 1)
                                {
                                    if (clock.ElapsedMilliseconds - said >= 5000)
                                    {
                                        said = clock.ElapsedMilliseconds;
                                        Log("copying " + name + " on the PS5: " + Theme.Size(done) + " of " + Theme.Size(total) + ", " + Rate(done, clock.ElapsedMilliseconds));
                                    }
                                    continue;
                                }
                                if (state == 2)
                                {
                                    Log("copied " + name + " on the PS5: " + Theme.Size(done) + " in " + (clock.ElapsedMilliseconds / 1000.0).ToString("0.0") + " s, " + Rate(done, clock.ElapsedMilliseconds));
                                    if (move)
                                    {
                                        long gone, goneBytes;
                                        string why;
                                        if (svc.Delete(source, out gone, out goneBytes, out why) == 0)
                                        {
                                            problems.Add(name + ": copied to the other drive, but the original could not be removed (" + (why.Length > 0 ? why : "refused") + ")");
                                            step.Made.Add(target);
                                        }
                                        else
                                        {
                                            Log("moved " + source + " to " + target + " on the PS5 (another drive: copied, original removed)");
                                            step.Moves.Add(new string[] { source, target });
                                        }
                                    }
                                    else step.Made.Add(target);
                                }
                                else problems.Add(name + ": " + (state == 4 ? "cancelled" : Svc.Why(error)));
                                break;
                            }
                        }
                    }
                }
                catch (Exception copyError)
                {
                    problems.Add(copyError.Message);
                }
                Post(delegate
                {
                    SetPs5Busy(false);
                    PushUndo(step);
                    if (problems.Count > 0) Info((move ? "Not everything was moved on the PS5:\n\n" : "Not everything was copied on the PS5:\n\n") + string.Join("\n", problems.ToArray()));
                    pane.Reload();
                });
            });
        }

        /// <summary>The address PS5-to-PC copies come from. The service port answers on the PS5's own
        /// networking only: its Ethernet port when that link is up (1 Gbit/s), else the home network.</summary>
        string DownloadHost()
        {
            List<Route> routes;
            lock (eng.Gate) routes = new List<Route>(eng.Routes);
            foreach (Route r in routes)
                if (r.Up && r.Enabled && !r.Lane && !r.Wifi && !r.Usb && !string.IsNullOrEmpty(r.Remote)) return r.Remote;
            return eng.Host;
        }

        class Ps5Refused : Exception
        {
            public Ps5Refused(string message) : base(message) { }
        }

        /// <summary>Every file below a PS5 folder as { PS5 path, PC path }; the PC folders are made here.</summary>
        static void WalkPs5(Svc svc, string dir, string target, List<string[]> todo, List<string> problems, int depth)
        {
            if (depth > 48) return;
            Directory.CreateDirectory(target);
            List<RemoteEntry> entries = svc.ListOne(dir);
            foreach (RemoteEntry entry in entries)
            {
                if (entry.IsLink) continue;
                string child = dir.TrimEnd('/') + "/" + entry.Name;
                string to = Path.Combine(target, SafeName(entry.Name));
                if (entry.IsDir) WalkPs5(svc, child, to, todo, problems, depth + 1);
                else todo.Add(new string[] { child, to, entry.Size.ToString() });
            }
        }

        /// <summary>Copies PS5 items into a PC folder, 4 MB at a time over the service port. A file
        /// that is already on the PC is left alone and counted.</summary>
        void Download(FilePane pane, string[] sources, string localFolder)
        {
            Download(pane, sources, localFolder, false);
        }

        /// <summary>0.21: move = Cut on the PS5, Paste on the PC: the originals are deleted from the
        /// PS5 only when every file arrived.</summary>
        void Download(FilePane pane, string[] sources, string localFolder, bool move)
        {
            if (ps5Busy)
            {
                Info("A PS5 copy or download is already going. Wait for it to finish.");
                return;
            }
            SetPs5Busy(true);
            // 0.25: every address the PS5's own networking answers on carries the copy at once: its
            // Ethernet port when that link is up (4 connections), and the home network (2). The USB
            // lanes can't: on those the receiver's sending side holds 1 KB at a time (receiver 86).
            List<object> hosts = new List<object>();        // a string: the service port there; a Route: a Realtek lane (0.26)
            string wired = DownloadHost();
            string firstHost = wired;
            int fastLaneCount = 0;
            string linksText = "";
            // 0.26: with receiver 87 the Realtek lanes send too (OP_READAT on the transfer port), up to 12 connections each
            if (eng.ReceiverVersion >= 87)
            {
                List<Route> all;
                lock (eng.Gate) all = new List<Route>(eng.Routes);
                foreach (Route r in all)
                {
                    if (!r.Up || !r.Enabled || !r.Lane || r.Usb || !r.Name.StartsWith("RTL")) continue;
                    int conns = Math.Max(4, Math.Min(r.Threads, LaneDownConnections));
                    for (int i = 0; i < conns; i++) hosts.Add(r);
                    linksText = (linksText.Length > 0 ? linksText + ", " : "") + r.Name + " x" + conns;
                    if (!r.LocalUsb2 && !r.OnUsb2) fastLaneCount++;
                }
            }
            // When fast USB 3.x Realtek lanes are active, let them carry the download alone (just like
            // PC->PS5 "one huge file"): mixing in 1G PS5 Ethernet creates 5x-slower straggler pieces that
            // force out-of-order writes and trigger NTFS ValidDataLength zero-fill stalls on the PC drive.
            if (fastLaneCount == 0)
            {
                for (int i = 0; i < 4; i++) hosts.Add(wired);
                linksText = (linksText.Length > 0 ? linksText + ", " : "") + (wired != eng.Host ? "PS5 Ethernet x4" : "Home network x4");
                if (wired != eng.Host)
                {
                    for (int i = 0; i < 2; i++) hosts.Add(eng.Host);
                    linksText += ", Home network x2";
                }
            }

            // 0.25: it shows among the transfers, and on the graph as "From PS5"
            Job job = new Job();
            job.Download = true;
            job.Name = (sources.Length == 1 ? Ps5Name(sources[0]) : sources.Length + " 项") + " (from the PS5)";
            job.RemoteDir = localFolder;
            job.Sources = sources;
            job.State = "Receiving";
            job.LinksUsed = linksText;
            job.Started = DateTime.Now;
            lock (eng.Gate) eng.Jobs.Add(job);

            Task.Factory.StartNew(delegate
            {
                List<string> problems = new List<string>();
                long gotFiles = 0, skipped = 0;
                bool cancelled = false;
                Stopwatch clock = Stopwatch.StartNew();
                List<DownFile> files = new List<DownFile>();
                try
                {
                    List<string[]> todo = new List<string[]>();
                    using (Svc svc = new Svc(firstHost))
                    {
                        foreach (string source in sources)
                        {
                            string name = Ps5Name(source);
                            bool found = false, isDir = false;
                            long size = 0;
                            foreach (RemoteEntry entry in svc.ListOne(Ps5Parent(source)))
                            {
                                if (entry.Name != name) continue;
                                found = true;
                                isDir = entry.IsDir;
                                size = entry.Size;
                            }
                            if (!found)
                            {
                                problems.Add(name + ": it isn't on the PS5 any more");
                                continue;
                            }
                            string target = Path.Combine(localFolder, SafeName(name));
                            if (isDir) WalkPs5(svc, source.TrimEnd('/'), target, todo, problems, 0);
                            else todo.Add(new string[] { source, target, size.ToString() });
                        }
                    }
                    ConcurrentQueue<DownPiece> pieces = new ConcurrentQueue<DownPiece>();
                    long total = 0;
                    foreach (string[] item in todo)
                    {
                        if (File.Exists(item[1]) || Directory.Exists(item[1]))
                        {
                            skipped++;
                            continue;
                        }
                        DownFile f = new DownFile();
                        f.Source = item[0];
                        f.Target = item[1];
                        f.Part = item[1] + ".part";
                        f.Size = long.Parse(item[2]);
                        Directory.CreateDirectory(Path.GetDirectoryName(f.Target));
                        f.Stream = new FileStream(f.Part, FileMode.Create, FileAccess.Write, FileShare.None, 4096, FileOptions.SequentialScan);
                        f.Stream.SetLength(f.Size);
                        files.Add(f);
                        total += f.Size;
                        const int pieceBytes = 8 << 20;   // 0.57: 8 MB pieces (half the round-trips & open/close calls)
                        long count = Math.Max(1, (f.Size + pieceBytes - 1) / pieceBytes);
                        f.Left = (int)count;
                        for (long n = 0; n < count; n++)
                        {
                            DownPiece piece = new DownPiece();
                            piece.File = f;
                            piece.Offset = n * pieceBytes;
                            piece.Length = (int)Math.Min(pieceBytes, Math.Max(0, f.Size - piece.Offset));
                            pieces.Enqueue(piece);
                        }
                    }
                    job.Files = files.Count;
                    Interlocked.Exchange(ref job.TotalBytes, total);
                    Log("copying " + files.Count + (files.Count == 1 ? " 文件" : " 个文件") + " (" + Theme.Size(total) + ") from the PS5 to " + localFolder + " over " + linksText);

                    // Dedicated sequential PC disk writer with 64-piece (512 MB) buffer + pooled 8 MB
                    // buffers (zero LOH GC churn) + in-order reorder to avoid NTFS VDL zero-fill stalls.
                    ConcurrentBag<byte[]> downPool = new ConcurrentBag<byte[]>();
                    Action<byte[]> returnDownBuf = delegate(byte[] b)
                    {
                        if (b != null && b.Length == (8 << 20) && downPool.Count < 96) downPool.Add(b);
                    };
                    BlockingCollection<DownWrite> writeQueue = new BlockingCollection<DownWrite>(64);
                    List<Thread> writers = new List<Thread>();
                    {
                        Thread wt = new Thread(delegate()
                        {
                            Action<DownFile, long, byte[], int> writeChunk = delegate(DownFile df, long off, byte[] buf, int len)
                            {
                                if (df.Stream.Position != off) df.Stream.Position = off;
                                df.Stream.Write(buf, 0, len);
                                Interlocked.Add(ref job.DoneBytes, len);
                                returnDownBuf(buf);
                            };
                            Action<DownFile, bool> drain = delegate(DownFile df, bool forceAll)
                            {
                                DownBuf nextBuf;
                                while (true)
                                {
                                    int skipLen;
                                    if (df.Written.TryGetValue(df.NextSeqOffset, out skipLen))
                                    {
                                        df.Written.Remove(df.NextSeqOffset);
                                        df.NextSeqOffset += skipLen;
                                        continue;
                                    }
                                    if (df.Pending.TryGetValue(df.NextSeqOffset, out nextBuf))
                                    {
                                        df.Pending.Remove(df.NextSeqOffset);
                                        writeChunk(df, df.NextSeqOffset, nextBuf.Data, nextBuf.Length);
                                        df.NextSeqOffset += nextBuf.Length;
                                        continue;
                                    }
                                    break;
                                }
                                if (forceAll || df.Pending.Count >= 96)
                                {
                                    foreach (KeyValuePair<long, DownBuf> kv in df.Pending)
                                    {
                                        writeChunk(df, kv.Key, kv.Value.Data, kv.Value.Length);
                                        if (kv.Key == df.NextSeqOffset) df.NextSeqOffset += kv.Value.Length;
                                        else df.Written[kv.Key] = kv.Value.Length;
                                    }
                                    df.Pending.Clear();
                                }
                            };
                            foreach (DownWrite dw in writeQueue.GetConsumingEnumerable())
                            {
                                DownFile f = dw.Piece.File;
                                bool last;
                                lock (f)
                                {
                                    last = --f.Left == 0;
                                    if (!f.Failed && dw.Data != null && dw.Length > 0)
                                    {
                                        try
                                        {
                                            f.Pending[dw.Piece.Offset] = new DownBuf { Data = dw.Data, Length = dw.Length };
                                            drain(f, last);
                                        }
                                        catch (Exception we)
                                        {
                                            if (!f.Failed) lock (problems) problems.Add(Ps5Name(f.Source) + ": " + we.Message);
                                            f.Failed = true;
                                            foreach (DownBuf db in f.Pending.Values) returnDownBuf(db.Data);
                                            f.Pending.Clear();
                                        }
                                    }
                                    else
                                    {
                                        returnDownBuf(dw.Data);
                                        if (last && !f.Failed && f.Pending.Count > 0)
                                        {
                                            try { drain(f, true); }
                                            catch (Exception we)
                                            {
                                                if (!f.Failed) lock (problems) problems.Add(Ps5Name(f.Source) + ": " + we.Message);
                                                f.Failed = true;
                                                foreach (DownBuf db in f.Pending.Values) returnDownBuf(db.Data);
                                                f.Pending.Clear();
                                            }
                                        }
                                    }
                                }
                                if (last && FinishDown(f)) Interlocked.Increment(ref job.FilesDone);
                            }
                        });
                        wt.IsBackground = true;
                        wt.Name = "from PS5 writer";
                        writers.Add(wt);
                        wt.Start();
                    }

                    List<Route> routeSnap;
                    lock (eng.Gate) routeSnap = new List<Route>(eng.Routes);
                    List<Thread> workers = new List<Thread>();
                    foreach (object workerHost in hosts)
                    {
                        Route lane = workerHost as Route;
                        string host = lane != null ? lane.Name : (string)workerHost;
                        Route statRoute = lane;
                        if (statRoute == null)
                        {
                            foreach (Route rr in routeSnap)
                                if (!rr.Usb && rr.Remote == host) { statRoute = rr; break; }
                        }
                        Thread worker = new Thread(delegate()
                        {
                            Exception lastErr = null;
                            for (int attempt = 0; attempt < 5 && !ps5Cancel && !job.Cancel.IsCancellationRequested && !pieces.IsEmpty; attempt++)
                            {
                                if (attempt > 0) Thread.Sleep(1500);
                                Queue<DownPiece> flying = new Queue<DownPiece>();
                                DownPiece piece = null;
                                Svc svc = null;
                                Socket laneSocket = null;
                                bool countedConn = false;
                                try
                                {
                                    if (lane != null)
                                    {
                                        laneSocket = Proto.Connect(lane.Local, lane.Remote, lane.Port, Proto.ConnectTimeoutMs);
                                        laneSocket.ReceiveBufferSize = 4 << 20;
                                    }
                                    else svc = new Svc(host);
                                    if (statRoute != null) { Interlocked.Increment(ref statRoute.Stat.Connections); countedConn = true; }
                                    lastErr = null;
                                    if (laneSocket != null)
                                    {
                                        // 0.57: 2-deep pipelining on Realtek lanes (hides RTT + PS5 pread latency)
                                        const int pipeDepth = 2;
                                        while (true)
                                        {
                                            while (flying.Count < pipeDepth && !ps5Cancel && !job.Cancel.IsCancellationRequested && pieces.TryDequeue(out piece))
                                            {
                                                if (piece.File.Failed || piece.Length == 0)
                                                {
                                                    writeQueue.Add(new DownWrite { Piece = piece, Data = null, Length = 0 });
                                                    piece = null;
                                                    continue;
                                                }
                                                LaneSendReadAt(laneSocket, piece.File.Source, piece.Offset, piece.Length);
                                                flying.Enqueue(piece);
                                                piece = null;
                                            }
                                            if (flying.Count == 0) break;
                                            DownPiece cur = flying.Dequeue();
                                            long size;
                                            byte[] data;
                                            int dataLen;
                                            int result = LaneRecvReadAt(laneSocket, downPool, out size, out data, out dataLen);
                                            DownFile f = cur.File;
                                            string refusal = result != 0 ? Svc.Why(result)
                                                           : size != f.Size || dataLen != cur.Length ? "the file changed on the PS5 while it was read" : null;
                                            if (refusal != null)
                                            {
                                                returnDownBuf(data);
                                                lock (f)
                                                {
                                                    if (!f.Failed) lock (problems) problems.Add(Ps5Name(f.Source) + ": " + refusal);
                                                    f.Failed = true;
                                                }
                                                writeQueue.Add(new DownWrite { Piece = cur, Data = null, Length = 0 });
                                            }
                                            else
                                            {
                                                if (statRoute != null)
                                                {
                                                    Interlocked.Add(ref statRoute.Stat.Bytes, dataLen);
                                                    Interlocked.Add(ref statRoute.Stat.Sent, dataLen);
                                                }
                                                else Interlocked.Add(ref downloadBytes, dataLen);
                                                writeQueue.Add(new DownWrite { Piece = cur, Data = data, Length = dataLen, Route = statRoute });
                                            }
                                        }
                                    }
                                    else
                                    {
                                        while (!ps5Cancel && !job.Cancel.IsCancellationRequested && pieces.TryDequeue(out piece))
                                        {
                                            DownFile f = piece.File;
                                            if (!f.Failed && piece.Length > 0)
                                            {
                                                long size;
                                                byte[] data;
                                                int result = svc.ReadAt(f.Source, piece.Offset, piece.Length, out size, out data);
                                                string refusal = result != 0 ? Svc.Why(result)
                                                               : size != f.Size || data.Length != piece.Length ? "the file changed on the PS5 while it was read" : null;
                                                if (refusal != null)
                                                {
                                                    lock (f)
                                                    {
                                                        if (!f.Failed) lock (problems) problems.Add(Ps5Name(f.Source) + ": " + refusal);
                                                        f.Failed = true;
                                                    }
                                                    writeQueue.Add(new DownWrite { Piece = piece, Data = null, Length = 0 });
                                                }
                                                else
                                                {
                                                    if (statRoute != null)
                                                    {
                                                        Interlocked.Add(ref statRoute.Stat.Bytes, data.Length);
                                                        Interlocked.Add(ref statRoute.Stat.Sent, data.Length);
                                                    }
                                                    else Interlocked.Add(ref downloadBytes, data.Length);
                                                    writeQueue.Add(new DownWrite { Piece = piece, Data = data, Length = data.Length, Route = statRoute });
                                                }
                                            }
                                            else
                                            {
                                                writeQueue.Add(new DownWrite { Piece = piece, Data = null, Length = 0 });
                                            }
                                            piece = null;
                                        }
                                    }
                                    break;
                                }
                                catch (Exception workerError)
                                {
                                    if (piece != null) pieces.Enqueue(piece);        // another connection or retry takes it
                                    while (flying.Count > 0) pieces.Enqueue(flying.Dequeue());
                                    lastErr = workerError;
                                }
                                finally
                                {
                                    if (countedConn && statRoute != null) Interlocked.Decrement(ref statRoute.Stat.Connections);
                                    if (svc != null) svc.Dispose();
                                    if (laneSocket != null) Proto.Close(laneSocket);
                                }
                            }
                            if (lastErr != null && !ps5Cancel && !job.Cancel.IsCancellationRequested && !pieces.IsEmpty)
                                lock (problems) problems.Add("a connection to " + host + " ended: " + lastErr.Message);
                        });
                        worker.IsBackground = true;
                        worker.Name = "from PS5";
                        workers.Add(worker);
                        worker.Start();
                    }
                    foreach (Thread worker in workers) worker.Join();
                    writeQueue.CompleteAdding();
                    foreach (Thread wt in writers) wt.Join();
                    writeQueue.Dispose();
                    cancelled = ps5Cancel || job.Cancel.IsCancellationRequested;
                }
                catch (Exception downloadError)
                {
                    lock (problems) problems.Add(downloadError.Message);
                }
                // whatever did not finish: its half-made file goes
                int unfinished = 0;
                foreach (DownFile f in files)
                {
                    if (f.Done) continue;
                    unfinished++;
                    try { f.Stream.Dispose(); } catch (Exception) { }
                    try { File.Delete(f.Part); } catch (Exception) { }
                }
                gotFiles = Thread.VolatileRead(ref job.FilesDone);
                if (cancelled) problems.Add("cancelled: the files that had arrived stay on the PC");
                else if (unfinished > 0 && problems.Count == 0) problems.Add(unfinished + " files were not copied");
                if (move)
                {
                    if (problems.Count > 0 || skipped > 0)
                        problems.Add("The originals were left on the PS5, because not every file was copied.");
                    else
                    {
                        try
                        {
                            using (Svc svc = new Svc(firstHost))
                            {
                                foreach (string source in sources)
                                {
                                    long gone, goneBytes;
                                    string why;
                                    if (svc.Delete(source, out gone, out goneBytes, out why) == 0)
                                        problems.Add(Ps5Name(source) + ": copied to the PC, but the original could not be removed (" + (why.Length > 0 ? why : "refused") + ")");
                                    else Log("moved to the PC, removed from the PS5: " + source);
                                }
                            }
                        }
                        catch (Exception removeError)
                        {
                            problems.Add("Copied to the PC, but the originals could not be removed from the PS5: " + removeError.Message);
                        }
                    }
                }
                long took = clock.ElapsedMilliseconds;
                long gotBytes = Interlocked.Read(ref job.DoneBytes);
                job.Seconds = took / 1000.0;
                job.Error = cancelled ? "" : problems.Count > 0 ? problems[0] : "";
                job.State = cancelled ? "Stopped" : gotFiles == 0 && problems.Count > 0 ? "Failed" : "Done";
                Log("from the PS5: " + gotFiles + (gotFiles == 1 ? " file, " : " files, ") + Theme.Size(gotBytes) + " in " + (took / 1000.0).ToString("0.0") + " s, " + Rate(gotBytes, took) +
                    (skipped > 0 ? "; " + skipped + " already on the PC, left alone" : ""));
                Post(delegate
                {
                    SetPs5Busy(false);
                    if (problems.Count > 0) Info("Not everything was copied from the PS5:\n\n" + string.Join("\n", problems.ToArray()));
                    else if (skipped > 0) Info(skipped + (skipped == 1 ? " file was" : " files were") + " already on the PC and left alone.");
                    pane.Reload();
                });
            });
        }

        const int LaneDownConnections = 12;

        static void LaneSendReadAt(Socket s, string path, long offset, int length)
        {
            byte[] ask = Proto.Packet(Proto.OpReadAt, false, offset, 0, 0, length, Encoding.UTF8.GetBytes(path));
            Proto.SendAll(s, ask, ask.Length);
        }

        static int LaneRecvReadAt(Socket s, ConcurrentBag<byte[]> pool, out long size, out byte[] data, out int dataLen)
        {
            byte[] head = new byte[13];
            Proto.ReadAll(s, head, 13);
            uint word = BitConverter.ToUInt32(head, 1);
            size = BitConverter.ToInt64(head, 5);
            if (head[0] != 1)
            {
                data = null;
                dataLen = 0;
                return word == 0 ? 5 : (int)word;
            }
            dataLen = (int)word;
            if (dataLen <= (8 << 20))
            {
                if (!pool.TryTake(out data)) data = new byte[8 << 20];
            }
            else
            {
                data = new byte[dataLen];
            }
            if (dataLen > 0) Proto.ReadAll(s, data, dataLen);
            return 0;
        }

        struct DownBuf
        {
            public byte[] Data;
            public int Length;
        }

        class DownWrite
        {
            public DownPiece Piece;
            public byte[] Data;
            public int Length;
            public Route Route;
        }

        long downloadBytes;         // 0.25: every byte copied from the PS5, for the graph's "From PS5" line
        readonly Meter downloadMeter = new Meter();

        class DownFile
        {
            public string Source, Target, Part;
            public long Size;
            public FileStream Stream;
            public int Left;            // pieces not yet done (guarded by the file itself)
            public long NextSeqOffset;  // next contiguous offset for sequential PC disk writes
            public SortedDictionary<long, DownBuf> Pending = new SortedDictionary<long, DownBuf>();
            public Dictionary<long, int> Written = new Dictionary<long, int>();
            public bool Failed, Done;
        }

        class DownPiece
        {
            public DownFile File;
            public long Offset;
            public int Length;
        }

        /// <summary>A file whose last piece is in: closed and given its name. False: it had failed.</summary>
        static bool FinishDown(DownFile f)
        {
            lock (f)
            {
                try { f.Stream.Dispose(); } catch (Exception) { }
                if (f.Failed)
                {
                    try { File.Delete(f.Part); } catch (Exception) { }
                    f.Done = true;          // dealt with: nothing left to clean up
                    return false;
                }
                try
                {
                    File.Move(f.Part, f.Target);
                    f.Done = true;
                    return true;
                }
                catch (Exception)
                {
                    f.Failed = true;
                    return false;
                }
            }
        }

        static string FreeCopyName(string folder, string name)
        {
            string first = CopyName(name);
            string target = Path.Combine(folder, first);
            for (int n = 2; File.Exists(target) || Directory.Exists(target); n++)
            {
                int dot = first.LastIndexOf('.');
                string numbered = dot > 0 ? first.Substring(0, dot) + " (" + n + ")" + first.Substring(dot) : first + " (" + n + ")";
                target = Path.Combine(folder, numbered);
            }
            return target;
        }

        /// <summary>0.21: Copy or Cut, then Paste, between PC folders: Windows' own copy, with its
        /// progress window and its questions when a name is taken.</summary>
        void LocalPaste(FilePane pane, string[] sources, string folder, bool move)
        {
            UndoStep step = new UndoStep();
            step.What = (move ? "move " : "copy ") + (sources.Length == 1 ? Path.GetFileName(sources[0].TrimEnd('\\')) : sources.Length + " 项") + " on the PC";
            Thread worker = new Thread(delegate()
            {
                List<string> problems = new List<string>();
                foreach (string source in sources)
                {
                    string name = Path.GetFileName(source.TrimEnd('\\'));
                    try
                    {
                        string fromPath = Path.GetFullPath(source).TrimEnd('\\');
                        string target = Path.Combine(folder, name);
                        bool same = string.Equals(Path.GetFullPath(target).TrimEnd('\\'), fromPath, StringComparison.OrdinalIgnoreCase);
                        if (same && move) continue;
                        if (same) target = FreeCopyName(folder, name);
                        bool isDir = Directory.Exists(source);
                        if (isDir && (Path.GetFullPath(target).TrimEnd('\\') + "\\").StartsWith(fromPath + "\\", StringComparison.OrdinalIgnoreCase))
                        {
                            problems.Add(name + ": a folder can't go into itself");
                            continue;
                        }
                        bool existed = File.Exists(target) || Directory.Exists(target);     // then Undo must not delete it
                        if (isDir)
                        {
                            if (move) ShellFiles.CopyOrMoveDirectory(source, target, true);
                            else ShellFiles.CopyOrMoveDirectory(source, target, false);
                        }
                        else if (File.Exists(source))
                        {
                            if (move) ShellFiles.CopyOrMoveFile(source, target, true);
                            else ShellFiles.CopyOrMoveFile(source, target, false);
                        }
                        else
                        {
                            problems.Add(name + ": it is no longer there");
                            continue;
                        }
                        Log((move ? "moved " : "copied ") + source + " to " + target);
                        if (move) step.Moves.Add(new string[] { source, target });
                        else if (!existed) step.Made.Add(target);
                    }
                    catch (OperationCanceledException)
                    {
                        break;
                    }
                    catch (Exception error)
                    {
                        problems.Add(name + ": " + error.Message);
                    }
                }
                Post(delegate
                {
                    PushUndo(step);
                    if (problems.Count > 0) Info((move ? "Not everything was moved:\n\n" : "Not everything was copied:\n\n") + string.Join("\n", problems.ToArray()));
                    pane.Reload();
                });
            });
            worker.SetApartmentState(ApartmentState.STA);
            worker.IsBackground = true;
            worker.Start();
        }

        void DeleteLocal(FilePane pane, List<Entry> picked)
        {
            foreach (Entry e in picked)
            {
                try
                {
                    if (e.IsDir)
                        ShellFiles.Recycle(e.Path);
                    else
                        ShellFiles.Recycle(e.Path);
                }
                catch (Exception error)
                {
                    Log("could not delete " + e.Path + ": " + error.Message);
                }
            }
            pane.Reload();
        }

        void DeleteOnPs5(FilePane pane, List<Entry> picked)
        {
            string host = eng.Host;
            Task.Factory.StartNew(delegate
            {
                List<string> refused = new List<string>();
                try
                {
                    using (Svc svc = new Svc(host))
                    {
                        foreach (Entry e in picked)
                        {
                            long files, bytes;
                            string message;
                            int result = svc.Delete(e.Path, out files, out bytes, out message);
                            if (result == 0) refused.Add(e.Name + ": " + (message.Length > 0 ? message : "not deleted"));
                            else Log("deleted " + e.Path + " from the PS5 (" + files + " files, " + Theme.Size(bytes) + ")");
                        }
                    }
                }
                catch (Exception error)
                {
                    refused.Add(error.Message);
                }
                Post(delegate
                {
                    if (refused.Count > 0)
                        Info("Not everything was deleted:\n\n" + string.Join("\n", refused.ToArray()) +
                             "\n\nThe receiver only deletes inside a drive's folders (for example /data/<folder>/<item> or /mnt/ext1/<folder>/<folder>/<item>), never a drive's top level.");
                    pane.Reload();
                });
            });
        }

        string Prompt(string caption, string label, string initial)
        {
            using (Form f = new Form())
            {
                f.Text = caption;
                f.FormBorderStyle = FormBorderStyle.FixedDialog;
                f.StartPosition = FormStartPosition.CenterParent;
                f.MinimizeBox = false;
                f.MaximizeBox = false;
                f.ShowInTaskbar = false;
                f.BackColor = Theme.Panel;
                f.ForeColor = Theme.Text;
                f.Font = Theme.Ui;
                f.ClientSize = new Size(Theme.S(380), Theme.S(118));
                Label l = new Label();
                l.Text = label;
                l.AutoSize = true;
                l.Location = new Point(Theme.S(14), Theme.S(14));
                TextBox box = Theme.MakeBox(initial, 350);
                box.Location = new Point(Theme.S(14), Theme.S(38));
                Button ok = Theme.MakeButton("确定", true);
                Button cancel = Theme.MakeButton("取消", false);
                ok.AutoSize = false; cancel.AutoSize = false;
                ok.Size = new Size(Theme.S(84), Theme.S(28));
                cancel.Size = new Size(Theme.S(84), Theme.S(28));
                ok.Location = new Point(Theme.S(188), Theme.S(76));
                cancel.Location = new Point(Theme.S(280), Theme.S(76));
                ok.DialogResult = DialogResult.OK;
                cancel.DialogResult = DialogResult.Cancel;
                f.AcceptButton = ok;
                f.CancelButton = cancel;
                f.Controls.Add(l);
                f.Controls.Add(box);
                f.Controls.Add(ok);
                f.Controls.Add(cancel);
                f.Shown += delegate { Theme.DarkTitle(f); box.SelectAll(); box.Focus(); };
                if (f.ShowDialog(this) != DialogResult.OK) return null;
                string name = box.Text.Trim();
                if (name.Length == 0 || name.IndexOfAny(new char[] { '/', '\\', ':', '*', '?', '"', '<', '>', '|' }) >= 0)
                {
                    Info("That name can't be used: leave out / \\ : * ? \" < > |");
                    return null;
                }
                return name;
            }
        }
    }
}


