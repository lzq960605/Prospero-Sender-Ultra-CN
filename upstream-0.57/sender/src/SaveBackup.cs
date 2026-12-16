// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra 0.57: PS5 & PS4 Savegame Backup and Safe Restore.
// Backs up savedata_prospero, savedata, metadata, and WAL-safe savedata.db (+ -wal/-shm).
// On restore, restores save folders and drops Sony's user_rebuild_force.dat flag so SceShellCore
// cleanly rebuilds savedata.db on next reboot without corrupting the live WAL database.
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Net.Sockets;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace PSUltra
{
    sealed class SaveBackupForm : Form
    {
        readonly Func<string> getHost;
        readonly Settings settings;
        readonly Action<string> log;
        readonly ComboBox profileBox = new ComboBox();
        readonly CheckBox ps5Box, ps4Box, trophyBox;
        readonly TextBox destBox;
        readonly Button browseBtn, backupBtn, restoreBtn, openBtn, closeBtn;
        readonly ProgressBar bar = new ProgressBar();
        readonly Label statusLabel = new Label();
        volatile bool busy, cancelRequested;
        string lastBackupDir = "";

        sealed class ProfileItem
        {
            public string Uid, Name;
            public override string ToString()
            {
                return string.IsNullOrEmpty(Name) ? Uid : Name + "  (" + Uid + ")";
            }
        }

        public SaveBackupForm(Func<string> getHost, Settings settings, Action<string> log)
        {
            this.getHost = getHost;
            this.settings = settings;
            this.log = log;

            Text = "Backup & Restore PS5 Saves";
            BackColor = Theme.Bg;
            ForeColor = Theme.Text;
            Font = Theme.Ui;
            FormBorderStyle = FormBorderStyle.FixedDialog;
            MaximizeBox = false;
            MinimizeBox = false;
            StartPosition = FormStartPosition.CenterParent;
            ClientSize = new Size(Theme.S(540), Theme.S(340));
            HandleCreated += delegate { Theme.Dark(this); };

            int pad = Theme.S(16), y = pad, w = ClientSize.Width - pad * 2;

            Label intro = new Label();
            intro.Text = "Back up your PS5 & PS4 saves (with WAL-safe save DBs) to this PC, or safely restore a backup.";
            intro.ForeColor = Theme.Dim;
            intro.Location = new Point(pad, y);
            intro.Size = new Size(w, Theme.S(20));
            Controls.Add(intro);
            y += Theme.S(30);

            Label pLbl = new Label();
            pLbl.Text = "PS5 Profile:";
            pLbl.ForeColor = Theme.Text;
            pLbl.Location = new Point(pad, y + Theme.S(4));
            pLbl.Size = new Size(Theme.S(90), Theme.S(22));
            Controls.Add(pLbl);

            profileBox.DropDownStyle = ComboBoxStyle.DropDownList;
            profileBox.BackColor = Theme.Panel2;
            profileBox.ForeColor = Theme.Text;
            profileBox.FlatStyle = FlatStyle.Flat;
            profileBox.Location = new Point(pad + Theme.S(96), y);
            profileBox.Size = new Size(w - Theme.S(96), Theme.S(26));
            Controls.Add(profileBox);
            y += Theme.S(38);

            ps5Box = Theme.MakeCheck("PS5 saves (savedata_prospero + metadata + DB)", true);
            ps5Box.Location = new Point(pad, y);
            Controls.Add(ps5Box);
            y += Theme.S(26);

            ps4Box = Theme.MakeCheck("PS4 saves (savedata + metadata + DB)", true);
            ps4Box.Location = new Point(pad, y);
            Controls.Add(ps4Box);
            y += Theme.S(26);

            trophyBox = Theme.MakeCheck("Trophies (/user/trophy2 + /user/trophy)", false);
            trophyBox.Location = new Point(pad, y);
            Controls.Add(trophyBox);
            y += Theme.S(34);

            Label dLbl = new Label();
            dLbl.Text = "Backup folder:";
            dLbl.ForeColor = Theme.Text;
            dLbl.Location = new Point(pad, y + Theme.S(4));
            dLbl.Size = new Size(Theme.S(96), Theme.S(22));
            Controls.Add(dLbl);

            string defaultDir = settings.Get("saveBackupDir",
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "PS5-Save-Backups"));
            destBox = Theme.MakeBox(defaultDir, w - Theme.S(186));
            destBox.Location = new Point(pad + Theme.S(96), y);
            Controls.Add(destBox);

            browseBtn = Theme.MakeButton("Browse...", false);
            browseBtn.Location = new Point(pad + w - Theme.S(82), y - 1);
            browseBtn.Size = new Size(Theme.S(82), Theme.S(26));
            browseBtn.Click += delegate
            {
                using (FolderBrowserDialog fbd = new FolderBrowserDialog())
                {
                    fbd.Description = "Choose where PS5 save backups are stored";
                    if (Directory.Exists(destBox.Text.Trim())) fbd.SelectedPath = destBox.Text.Trim();
                    if (fbd.ShowDialog(this) == DialogResult.OK)
                    {
                        destBox.Text = fbd.SelectedPath;
                        settings.Set("saveBackupDir", fbd.SelectedPath);
                        settings.Save();
                    }
                }
            };
            Controls.Add(browseBtn);
            y += Theme.S(42);

            bar.Location = new Point(pad, y);
            bar.Size = new Size(w, Theme.S(14));
            bar.Style = ProgressBarStyle.Continuous;
            Controls.Add(bar);
            y += Theme.S(22);

            statusLabel.Location = new Point(pad, y);
            statusLabel.Size = new Size(w, Theme.S(38));
            statusLabel.ForeColor = Theme.Dim;
            statusLabel.Text = "Scanning PS5 profiles...";
            Controls.Add(statusLabel);
            y += Theme.S(44);

            backupBtn = Theme.MakeButton("Backup Saves", true);
            backupBtn.Location = new Point(pad, y);
            backupBtn.Size = new Size(Theme.S(125), Theme.S(30));
            backupBtn.Enabled = false;
            backupBtn.Click += delegate { StartBackup(); };
            Controls.Add(backupBtn);

            restoreBtn = Theme.MakeButton("Restore Backup...", false);
            restoreBtn.Location = new Point(pad + Theme.S(134), y);
            restoreBtn.Size = new Size(Theme.S(135), Theme.S(30));
            restoreBtn.Enabled = false;
            restoreBtn.Click += delegate { StartRestore(); };
            Controls.Add(restoreBtn);

            openBtn = Theme.MakeButton("Open Folder", false);
            openBtn.Location = new Point(pad + Theme.S(278), y);
            openBtn.Size = new Size(Theme.S(105), Theme.S(30));
            openBtn.Visible = false;
            openBtn.Click += delegate
            {
                if (!string.IsNullOrEmpty(lastBackupDir) && Directory.Exists(lastBackupDir))
                    try { System.Diagnostics.Process.Start("explorer.exe", lastBackupDir); } catch (Exception) { }
            };
            Controls.Add(openBtn);

            closeBtn = Theme.MakeButton("Close", false);
            closeBtn.Location = new Point(pad + w - Theme.S(82), y);
            closeBtn.Size = new Size(Theme.S(82), Theme.S(30));
            closeBtn.Click += delegate
            {
                if (busy) { cancelRequested = true; SetStatus("Cancelling...", Theme.Warn); }
                else Close();
            };
            Controls.Add(closeBtn);

            FormClosing += delegate(object s, FormClosingEventArgs e)
            {
                if (busy) { cancelRequested = true; e.Cancel = true; SetStatus("Cancelling...", Theme.Warn); }
            };

            Shown += delegate { LoadProfiles(); };
        }

        void Post(Action a)
        {
            if (IsDisposed || !IsHandleCreated) return;
            try { BeginInvoke((MethodInvoker)delegate { if (!IsDisposed) a(); }); } catch (Exception) { }
        }

        void SetStatus(string text, Color color)
        {
            Post(delegate { statusLabel.Text = text; statusLabel.ForeColor = color; });
        }

        void SetBusy(bool on)
        {
            busy = on;
            Post(delegate
            {
                profileBox.Enabled = !on;
                ps5Box.Enabled = !on;
                ps4Box.Enabled = !on;
                trophyBox.Enabled = !on;
                destBox.Enabled = !on;
                browseBtn.Enabled = !on;
                backupBtn.Enabled = !on && profileBox.Items.Count > 0;
                restoreBtn.Enabled = !on;
                closeBtn.Text = on ? "Cancel" : "Close";
            });
        }

        void LoadProfiles()
        {
            string host = getHost();
            Task.Factory.StartNew(delegate
            {
                List<ProfileItem> found = new List<ProfileItem>();
                string err = null;
                try
                {
                    using (Svc svc = new Svc(host))
                    {
                        svc.SetTimeout(5000);
                        List<RemoteEntry> entries = svc.ListOne("/user/home");
                        if (entries != null)
                        {
                            foreach (RemoteEntry e in entries)
                            {
                                if (!e.IsDir || !Regex.IsMatch(e.Name, "^[0-9a-fA-F]{8}$")) continue;
                                ProfileItem pi = new ProfileItem { Uid = e.Name, Name = "" };
                                try
                                {
                                    byte[] raw = svc.Read("/user/home/" + e.Name + "/username.dat", 0);
                                    if (raw != null && raw.Length > 0)
                                    {
                                        int end = Array.IndexOf<byte>(raw, 0);
                                        string name = Encoding.UTF8.GetString(raw, 0, end >= 0 ? end : raw.Length).Trim();
                                        if (name.Length > 0 && name.Length <= 48) pi.Name = name;
                                    }
                                }
                                catch (Exception) { }
                                found.Add(pi);
                            }
                        }
                    }
                }
                catch (Exception ex) { err = ex.Message; }

                Post(delegate
                {
                    profileBox.Items.Clear();
                    foreach (ProfileItem pi in found) profileBox.Items.Add(pi);
                    if (profileBox.Items.Count > 0)
                    {
                        profileBox.SelectedIndex = 0;
                        backupBtn.Enabled = true;
                        restoreBtn.Enabled = true;
                        SetStatus("Found " + found.Count + (found.Count == 1 ? " PS5 profile." : " PS5 profiles.") + " Ready.", Theme.Good);
                    }
                    else
                    {
                        restoreBtn.Enabled = err == null;
                        SetStatus(err != null ? "Could not read /user/home: " + err : "No profiles found under /user/home.", Theme.Bad);
                    }
                });
            });
        }

        static void WalkRemote(Svc svc, string root, List<KeyValuePair<string, long>> files, Func<bool> stop)
        {
            Queue<string> q = new Queue<string>();
            q.Enqueue(root.TrimEnd('/'));
            while (q.Count > 0 && !stop())
            {
                List<string> batch = new List<string>();
                while (q.Count > 0 && batch.Count < 32) batch.Add(q.Dequeue());
                Dictionary<string, List<RemoteEntry>> listed = svc.ListMany(batch);
                foreach (string dir in batch)
                {
                    List<RemoteEntry> items;
                    if (!listed.TryGetValue(dir, out items) || items == null) continue;
                    foreach (RemoteEntry e in items)
                    {
                        if (e.Name == "_tmp_sdmemory") continue;
                        string full = dir + "/" + e.Name;
                        if (e.IsDir) q.Enqueue(full);
                        else if (!e.IsLink) files.Add(new KeyValuePair<string, long>(full, e.Size));
                    }
                }
            }
        }

        void StartBackup()
        {
            ProfileItem profile = profileBox.SelectedItem as ProfileItem;
            if (profile == null) return;
            if (!ps5Box.Checked && !ps4Box.Checked && !trophyBox.Checked)
            {
                MessageBox.Show(this, "Select at least one category to back up.", "Backup Saves", MessageBoxButtons.OK, MessageBoxIcon.Information);
                return;
            }
            string baseDir = destBox.Text.Trim();
            if (baseDir.Length == 0) return;
            settings.Set("saveBackupDir", baseDir);
            settings.Save();

            bool doPs5 = ps5Box.Checked, doPs4 = ps4Box.Checked, doTrophy = trophyBox.Checked;
            string host = getHost();
            string stamp = DateTime.Now.ToString("yyyy-MM-dd_HHmm");
            string safeName = Regex.Replace(string.IsNullOrEmpty(profile.Name) ? profile.Uid : profile.Name + "-" + profile.Uid, @"[^\w\-]", "_");
            string outDir = Path.Combine(baseDir, "PS5-Saves-" + safeName + "-" + stamp);

            cancelRequested = false;
            SetBusy(true);
            Post(delegate { bar.Value = 0; openBtn.Visible = false; });

            Task.Factory.StartNew(delegate
            {
                try
                {
                    SetStatus("Scanning save directories on PS5...", Theme.Text);
                    List<string> dirs = new List<string>();
                    List<KeyValuePair<string, long>> files = new List<KeyValuePair<string, long>>();
                    if (doPs5)
                    {
                        dirs.Add("/user/home/" + profile.Uid + "/savedata_prospero");
                        dirs.Add("/user/home/" + profile.Uid + "/savedata_prospero_meta");
                        dirs.Add("/system_data/savedata_prospero/" + profile.Uid + "/db/user");
                    }
                    if (doPs4)
                    {
                        dirs.Add("/user/home/" + profile.Uid + "/savedata");
                        dirs.Add("/user/home/" + profile.Uid + "/savedata_meta");
                        dirs.Add("/system_data/savedata/" + profile.Uid + "/db/user");
                    }
                    if (doTrophy)
                    {
                        dirs.Add("/user/trophy2");
                        dirs.Add("/user/trophy");
                    }

                    using (Svc svc = new Svc(host))
                    {
                        svc.SetTimeout(15000);
                        byte[] uname = svc.Read("/user/home/" + profile.Uid + "/username.dat", 0);
                        if (uname != null)
                        {
                            string uLocal = Path.Combine(outDir, "user", "home", profile.Uid, "username.dat");
                            Directory.CreateDirectory(Path.GetDirectoryName(uLocal));
                            File.WriteAllBytes(uLocal, uname);
                        }
                        foreach (string d in dirs)
                        {
                            if (cancelRequested) break;
                            WalkRemote(svc, d, files, delegate { return cancelRequested; });
                        }
                    }

                    if (cancelRequested) { SetStatus("Backup cancelled.", Theme.Warn); return; }
                    if (files.Count == 0) { SetStatus("No save files found for " + profile + ".", Theme.Warn); return; }

                    long totalBytes = 0;
                    foreach (KeyValuePair<string, long> kv in files) totalBytes += kv.Value;
                    Directory.CreateDirectory(outDir);

                    ConcurrentQueue<KeyValuePair<string, long>> queue = new ConcurrentQueue<KeyValuePair<string, long>>(files);
                    int doneFiles = 0, errors = 0;
                    long doneBytes = 0;
                    int totalFiles = files.Count;

                    List<Thread> workers = new List<Thread>();
                    for (int w = 0; w < 4; w++)
                    {
                        Thread t = new Thread(delegate()
                        {
                            try
                            {
                                using (Svc svc = new Svc(host))
                                {
                                    svc.SetTimeout(30000);
                                    KeyValuePair<string, long> item;
                                    while (!cancelRequested && queue.TryDequeue(out item))
                                    {
                                        string rpath = item.Key;
                                        long fsize = item.Value;
                                        string rel = rpath.TrimStart('/').Replace('/', Path.DirectorySeparatorChar);
                                        string lpath = Path.Combine(outDir, rel);
                                        try
                                        {
                                            Directory.CreateDirectory(Path.GetDirectoryName(lpath));
                                            if (fsize <= (8L << 20))
                                            {
                                                byte[] data = svc.Read(rpath, 0);
                                                if (data != null)
                                                {
                                                    File.WriteAllBytes(lpath, data);
                                                    Interlocked.Add(ref doneBytes, data.Length);
                                                }
                                                else Interlocked.Increment(ref errors);
                                            }
                                            else
                                            {
                                                using (FileStream fs = new FileStream(lpath, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20))
                                                {
                                                    long off = 0;
                                                    while (off < fsize && !cancelRequested)
                                                    {
                                                        int chunk = (int)Math.Min(4L << 20, fsize - off);
                                                        long sz;
                                                        byte[] data;
                                                        int rc = svc.ReadAt(rpath, off, chunk, out sz, out data);
                                                        if (rc != 0 || data.Length == 0) { Interlocked.Increment(ref errors); break; }
                                                        fs.Write(data, 0, data.Length);
                                                        off += data.Length;
                                                        Interlocked.Add(ref doneBytes, data.Length);
                                                    }
                                                }
                                            }
                                        }
                                        catch (Exception) { Interlocked.Increment(ref errors); }
                                        int df = Interlocked.Increment(ref doneFiles);
                                        long db = Interlocked.Read(ref doneBytes);
                                        int pct = totalFiles > 0 ? Math.Min(100, (int)(df * 100L / totalFiles)) : 0;
                                        Post(delegate
                                        {
                                            bar.Value = pct;
                                            statusLabel.ForeColor = Theme.Text;
                                            statusLabel.Text = string.Format("Backing up {0} / {1} files ({2} / {3})...",
                                                df, totalFiles, Theme.Size(db), Theme.Size(totalBytes));
                                        });
                                    }
                                }
                            }
                            catch (Exception) { }
                        });
                        t.IsBackground = true;
                        workers.Add(t);
                        t.Start();
                    }
                    foreach (Thread t in workers) t.Join();

                    if (cancelRequested) { SetStatus("Backup cancelled.", Theme.Warn); return; }

                    StringBuilder manifest = new StringBuilder();
                    manifest.AppendLine("Prospero Sender Ultra " + Proto.Version + " Save Backup");
                    manifest.AppendLine("Date: " + DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss"));
                    manifest.AppendLine("Profile: " + profile);
                    manifest.AppendLine("UID: " + profile.Uid);
                    manifest.AppendLine("Files: " + doneFiles + " (" + Theme.Size(doneBytes) + ")");
                    manifest.AppendLine("Errors: " + errors);
                    File.WriteAllText(Path.Combine(outDir, "backup-manifest.txt"), manifest.ToString(), Encoding.UTF8);

                    lastBackupDir = outDir;
                    log("save backup: " + doneFiles + " files (" + Theme.Size(doneBytes) + ") saved to " + outDir + (errors > 0 ? " (" + errors + " skipped)" : ""));
                    Post(delegate
                    {
                        bar.Value = 100;
                        openBtn.Visible = true;
                        statusLabel.ForeColor = errors > 0 ? Theme.Warn : Theme.Good;
                        statusLabel.Text = "Backup complete! " + doneFiles + " files (" + Theme.Size(doneBytes) + ")" +
                            (errors > 0 ? " (" + errors + " skipped)" : "") + "\n" + outDir;
                    });
                }
                catch (Exception ex)
                {
                    SetStatus("Backup failed: " + ex.Message, Theme.Bad);
                }
                finally { SetBusy(false); }
            });
        }

        void StartRestore()
        {
            string pickDir;
            using (FolderBrowserDialog fbd = new FolderBrowserDialog())
            {
                fbd.Description = "Select a PS5-Saves-... backup folder to restore";
                if (Directory.Exists(destBox.Text.Trim())) fbd.SelectedPath = destBox.Text.Trim();
                if (fbd.ShowDialog(this) != DialogResult.OK) return;
                pickDir = fbd.SelectedPath;
            }

            string homeDir = Path.Combine(pickDir, "user", "home");
            if (!Directory.Exists(homeDir))
            {
                MessageBox.Show(this, "That folder does not contain a PS5 save backup (missing user\\home\\<uid>).",
                    "Restore Backup", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            string[] uidDirs = Directory.GetDirectories(homeDir);
            List<string> uids = new List<string>();
            foreach (string d in uidDirs)
            {
                string n = Path.GetFileName(d);
                if (Regex.IsMatch(n, "^[0-9a-fA-F]{8}$")) uids.Add(n);
            }
            if (uids.Count == 0)
            {
                MessageBox.Show(this, "No valid 8-digit PS5 profile folder found in that backup.",
                    "Restore Backup", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }

            DialogResult ok = MessageBox.Show(this,
                "Restore saves for profile " + string.Join(", ", uids.ToArray()) + " to the PS5?\n\n" +
                "This restores save folders and creates Sony's user_rebuild_force.dat flag so the PS5 cleanly rebuilds savedata.db on next reboot (never overwrites the live WAL database).",
                "Confirm Safe Restore", MessageBoxButtons.YesNo, MessageBoxIcon.Question);
            if (ok != DialogResult.Yes) return;

            string host = getHost();
            cancelRequested = false;
            SetBusy(true);
            Post(delegate { bar.Value = 0; openBtn.Visible = false; });

            Task.Factory.StartNew(delegate
            {
                try
                {
                    // Collect all files under user/ (skipping savedata.db* in system_data — we use user_rebuild_force.dat instead!)
                    List<KeyValuePair<string, string>> toSend = new List<KeyValuePair<string, string>>();
                    bool restoredPs5 = false, restoredPs4 = false;
                    string userRoot = Path.Combine(pickDir, "user");
                    foreach (string localFile in Directory.GetFiles(userRoot, "*", SearchOption.AllDirectories))
                    {
                        string rel = localFile.Substring(pickDir.Length).TrimStart('\\', '/').Replace('\\', '/');
                        if (rel.EndsWith("/savedata.db") || rel.EndsWith("/savedata.db-wal") || rel.EndsWith("/savedata.db-shm")) continue;
                        if (rel.Contains("/savedata_prospero/")) restoredPs5 = true;
                        if (rel.Contains("/savedata/")) restoredPs4 = true;
                        toSend.Add(new KeyValuePair<string, string>(localFile, "/" + rel));
                    }

                    if (toSend.Count == 0) { SetStatus("No save files found to restore.", Theme.Warn); return; }

                    int sent = 0, errors = 0, total = toSend.Count;
                    Socket sock = Proto.Connect(null, host, Proto.Port, 5000);
                    try
                    {
                        foreach (KeyValuePair<string, string> pair in toSend)
                        {
                            if (cancelRequested) break;
                            try
                            {
                                byte[] fileBytes = File.ReadAllBytes(pair.Key);
                                byte[] pathBytes = Encoding.UTF8.GetBytes(pair.Value);
                                if (fileBytes.Length == 0)
                                {
                                    byte[] pkt = Proto.Packet(Proto.OpFileChunk, false, 0, 0, 0, 0, pathBytes);
                                    Proto.SendAll(sock, pkt, pkt.Length);
                                    byte[] ack = new byte[1]; Proto.ReadAll(sock, ack, 1);
                                }
                                else
                                {
                                    int off = 0;
                                    while (off < fileBytes.Length)
                                    {
                                        int len = Math.Min(Proto.ChunkSize, fileBytes.Length - off);
                                        byte[] chunk = new byte[len];
                                        Buffer.BlockCopy(fileBytes, off, chunk, 0, len);
                                        byte[] pkt = Proto.Packet(Proto.OpFileChunk, false, off, fileBytes.Length, len, len, pathBytes);
                                        Proto.SendAll(sock, pkt, pkt.Length);
                                        Proto.SendAll(sock, chunk, len);
                                        byte[] ack = new byte[1]; Proto.ReadAll(sock, ack, 1);
                                        off += len;
                                    }
                                }
                            }
                            catch (Exception) { errors++; }
                            sent++;
                            int pct = Math.Min(100, (int)(sent * 100L / total));
                            Post(delegate
                            {
                                bar.Value = pct;
                                statusLabel.ForeColor = Theme.Text;
                                statusLabel.Text = string.Format("Restoring {0} / {1} files...", sent, total);
                            });
                        }

                        // Drop Sony's user_rebuild_force.dat flag so SceShellCore cleanly rebuilds savedata.db on next reboot
                        if (!cancelRequested)
                        {
                            foreach (string uid in uids)
                            {
                                if (restoredPs5)
                                {
                                    byte[] p5 = Encoding.UTF8.GetBytes("/system_data/savedata_prospero/" + uid + "/db/user_rebuild_force.dat");
                                    byte[] pkt = Proto.Packet(Proto.OpFileChunk, false, 0, 0, 0, 0, p5);
                                    Proto.SendAll(sock, pkt, pkt.Length);
                                    byte[] ack = new byte[1]; Proto.ReadAll(sock, ack, 1);
                                }
                                if (restoredPs4)
                                {
                                    byte[] p4 = Encoding.UTF8.GetBytes("/system_data/savedata/" + uid + "/db/user_rebuild_force.dat");
                                    byte[] pkt = Proto.Packet(Proto.OpFileChunk, false, 0, 0, 0, 0, p4);
                                    Proto.SendAll(sock, pkt, pkt.Length);
                                    byte[] ack = new byte[1]; Proto.ReadAll(sock, ack, 1);
                                }
                            }
                        }
                    }
                    finally { Proto.Close(sock); }

                    if (cancelRequested) { SetStatus("Restore cancelled.", Theme.Warn); return; }
                    log("save restore: " + sent + " files restored for " + string.Join(", ", uids.ToArray()) + "; user_rebuild_force.dat written (reboot PS5 to rebuild DB)");
                    SetStatus("Restore complete (" + sent + " files)! Reboot your PS5 so it cleanly rebuilds savedata.db.", errors > 0 ? Theme.Warn : Theme.Good);
                }
                catch (Exception ex)
                {
                    SetStatus("Restore failed: " + ex.Message, Theme.Bad);
                }
                finally { SetBusy(false); }
            });
        }
    }
}
