// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra: Safe Connect (0.43), ported from Safe Connect 1.1 (native/safe_connect.cpp).
// Keeps the PS5 from downloading a system update. The PS5 saves an update in /update, as
// PS5UPDATE.PUP.net.temp while it downloads and PS5UPDATE.PUP when done. Over FTP this:
//   - deletes any PS5UPDATE* file there (a finished or half-finished download),
//   - makes a folder at each of those names, so a download has nowhere to go,
//   - puts a read-only "prospero-sender-update-blocker" file in each folder and makes the folders
//     read-only (SITE CHMOD 444 / 555).
// The names are Safe Connect's and Prospero Sender Turbo's, so any of them can undo a block made
// by another. The FTP server is the receiver's own (port 2122, receiver 77+) or an FTP payload (2121).
using System;
using System.Collections.Generic;
using System.Net.Sockets;
using System.Text;
using System.Text.RegularExpressions;

namespace PSUltra
{
    enum UpdateState { Blocked, Open, UpdateFile, NoFolder }

    class SafeConnectResult
    {
        public bool Ok;                     // the FTP server answered and the steps ran
        public string Error = "";           // why not, when !Ok
        public int Port;                    // the FTP port that answered
        public List<string> Paths = new List<string>();
        public List<UpdateState> States = new List<UpdateState>();

        public bool AllBlocked
        {
            get
            {
                if (States.Count == 0) return false;
                foreach (UpdateState s in States) if (s != UpdateState.Blocked) return false;
                return true;
            }
        }

        public bool NeedsBlock
        {
            get
            {
                foreach (UpdateState s in States) if (s == UpdateState.Open || s == UpdateState.UpdateFile) return true;
                return false;
            }
        }

        public bool NoFolder
        {
            get { return States.Count > 0 && States[0] == UpdateState.NoFolder; }
        }

        public static string Text(UpdateState s)
        {
            switch (s)
            {
                case UpdateState.Blocked: return "BLOCKED";
                case UpdateState.Open: return "OPEN";
                case UpdateState.UpdateFile: return "AN UPDATE IS DOWNLOADED HERE";
                default: return "folder not reachable";
            }
        }
    }

    static class SafeConnect
    {
        public const int ReceiverFtpPort = 2122;     // the receiver's own FTP server (ftp_server.c)
        public const int PayloadFtpPort = 2121;      // most PS5 FTP payloads
        const string UpdateDir = "/update";
        static readonly string[] UpdateNames = { "PS5UPDATE.PUP", "PS5UPDATE.PUP.net.temp" };
        const string Dummy = "prospero-sender-update-blocker";
        const string DummyText = "Made by Safe Connect (Prospero Sender Ultra) so the PS5 can't save a system update here.\n" +
                                 "Undo it with Safe Connect > Remove blocker, or safe_connect_unblock.elf.\n";

        public enum Op { Check, Block, Unblock }

        /// <summary>Runs one action on the PS5 at host, over the first FTP port in ports that answers.
        /// say gets a line for each step taken.</summary>
        public static SafeConnectResult Run(string host, int[] ports, Op action, Action<string> say)
        {
            SafeConnectResult result = new SafeConnectResult();
            List<string> tried = new List<string>();
            foreach (int port in ports)
            {
                Ftp ftp = new Ftp();
                string error;
                if (!ftp.Open(host, port, out error))
                {
                    tried.Add(error);
                    continue;
                }
                result.Port = port;
                try
                {
                    bool done = action == Op.Block ? Block(ftp, result, say)
                              : action == Op.Unblock ? Unblock(ftp, result, say)
                              : State(ftp, result);
                    result.Ok = done;
                    if (!done) result.Error = "the FTP connection to " + host + ":" + port + " dropped";
                }
                catch (Exception e)
                {
                    result.Ok = false;
                    result.Error = "FTP at " + host + ":" + port + ": " + e.Message;
                }
                finally
                {
                    ftp.Close();
                }
                return result;
            }
            result.Error = string.Join("; ", tried.ToArray());
            return result;
        }

        static bool IsUpdateName(string name)
        {
            return name.StartsWith("PS5UPDATE", StringComparison.OrdinalIgnoreCase);
        }

        static void AddName(List<string> names, string name)
        {
            if (!names.Contains(name)) names.Add(name);
        }

        static List<string> Names(List<FtpEntry> entries)
        {
            List<string> names = new List<string>(UpdateNames);
            if (entries != null)
                foreach (FtpEntry e in entries)
                    if (e.Dir && IsUpdateName(e.Name)) AddName(names, e.Name);
            return names;
        }

        /// <summary>'d' a folder, 'f' a file, '\0' nothing there; null: the connection failed.</summary>
        static char? Kind(Ftp ftp, string name)
        {
            int code;
            List<FtpEntry> entries = ftp.List(UpdateDir, out code);
            if (code == -1) return null;
            if (entries != null)
                foreach (FtpEntry e in entries)
                    if (e.Name == name) return e.Dir ? 'd' : 'f';
            return '\0';
        }

        static bool State(Ftp ftp, SafeConnectResult result)
        {
            result.Paths.Clear();
            result.States.Clear();
            int code;
            List<FtpEntry> entries = ftp.List(UpdateDir, out code);
            if (code == -1) return false;
            if (entries == null)
            {
                foreach (string name in UpdateNames)
                {
                    result.Paths.Add(UpdateDir + "/" + name);
                    result.States.Add(UpdateState.NoFolder);
                }
                return true;
            }
            foreach (string name in Names(entries))
            {
                UpdateState s = UpdateState.Open;
                foreach (FtpEntry e in entries)
                    if (e.Name == name) s = e.Dir ? UpdateState.Blocked : UpdateState.UpdateFile;
                result.Paths.Add(UpdateDir + "/" + name);
                result.States.Add(s);
            }
            return true;
        }

        static bool Block(Ftp ftp, SafeConnectResult result, Action<string> say)
        {
            int code;
            List<FtpEntry> entries = ftp.List(UpdateDir, out code);
            if (code == -1) return false;
            if (entries == null)
            {
                say("Safe Connect: " + UpdateDir + " can't be opened over FTP");
                return State(ftp, result);
            }
            List<string> names = Names(entries);
            // a finished or half-finished download: gone, so it can't install; its name gets blocked too
            foreach (FtpEntry e in entries)
            {
                if (e.Dir || !IsUpdateName(e.Name)) continue;
                string file = UpdateDir + "/" + e.Name;
                say("Safe Connect: deleting the downloaded update " + file + " (" + e.Size + " bytes)");
                if (ftp.Command("DELE " + file) < 0) return false;
                AddName(names, e.Name);
            }
            foreach (string name in names)
            {
                string path = UpdateDir + "/" + name, dummy = path + "/" + Dummy;
                say("Safe Connect: blocking " + path);
                char? kind = Kind(ftp, name);
                if (kind == null) return false;
                if (kind != 'd' && ftp.Command("MKD " + path) < 0) return false;
                if (ftp.Store(dummy, Encoding.ASCII.GetBytes(DummyText)) == -1) return false;
                if (ftp.Command("SITE CHMOD 444 " + dummy) < 0) return false;
                if (ftp.Command("SITE CHMOD 555 " + path) < 0) return false;
            }
            ftp.Command("CWD /");
            return State(ftp, result);
        }

        static bool Unblock(Ftp ftp, SafeConnectResult result, Action<string> say)
        {
            int code;
            List<FtpEntry> entries = ftp.List(UpdateDir, out code);
            if (code == -1) return false;
            foreach (string name in Names(entries))
            {
                char? kind = Kind(ftp, name);
                if (kind == null) return false;
                if (kind != 'd') continue;
                string path = UpdateDir + "/" + name, dummy = path + "/" + Dummy;
                say("Safe Connect: removing " + path);
                ftp.Command("SITE CHMOD 777 " + path);
                ftp.Command("SITE CHMOD 666 " + dummy);
                ftp.Command("DELE " + dummy);
                ftp.Command("CWD /");
                int rc = ftp.Command("RMD " + path);
                if (rc < 0) return false;
                if (rc / 100 != 2) say("Safe Connect: " + path + " was left (not empty, or the server refused)");
            }
            return State(ftp, result);
        }
    }

    class FtpEntry
    {
        public string Name;
        public bool Dir;
        public long Size;
    }

    /// <summary>The small FTP client Safe Connect uses (passive mode, MLSD listings).</summary>
    class Ftp
    {
        const int TimeoutMs = 8000;
        Socket ctrl;
        string host;
        byte[] inBuf = new byte[16384];
        int inLen;
        public string Reply = "";

        static Socket Connect(string host, int port)
        {
            Socket s = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
            try
            {
                IAsyncResult ar = s.BeginConnect(host, port, null, null);
                if (!ar.AsyncWaitHandle.WaitOne(TimeoutMs) || !s.Connected)
                {
                    s.Close();
                    return null;
                }
                s.EndConnect(ar);
                s.ReceiveTimeout = TimeoutMs;
                s.SendTimeout = TimeoutMs;
                return s;
            }
            catch (Exception)
            {
                s.Close();
                return null;
            }
        }

        public bool Open(string host, int port, out string error)
        {
            this.host = host;
            inLen = 0;
            ctrl = Connect(host, port);
            error = "";
            if (ctrl == null)
            {
                error = "no FTP server answers at " + host + ":" + port;
                return false;
            }
            int code = ReadReply();
            if (code / 100 == 2)
            {
                code = Command("USER anonymous");
                if (code == 331) code = Command("PASS anonymous@");
            }
            if (code / 100 != 2)
            {
                error = "the FTP server at " + host + ":" + port + " didn't let us in (" + (code < 0 ? "no answer" : Reply) + ")";
                ctrl.Close();
                ctrl = null;
                return false;
            }
            Command("TYPE I");
            return true;
        }

        public void Close()
        {
            if (ctrl == null) return;
            try { Command("QUIT"); } catch (Exception) { }
            try { ctrl.Close(); } catch (Exception) { }
            ctrl = null;
        }

        string ReadLine()
        {
            for (;;)
            {
                int nl = Array.IndexOf(inBuf, (byte)'\n', 0, inLen);
                if (nl >= 0)
                {
                    string line = Encoding.UTF8.GetString(inBuf, 0, nl).TrimEnd('\r', '\n');
                    Buffer.BlockCopy(inBuf, nl + 1, inBuf, 0, inLen - nl - 1);
                    inLen -= nl + 1;
                    return line;
                }
                if (inLen >= inBuf.Length) inLen = 0;
                int got;
                try { got = ctrl.Receive(inBuf, inLen, inBuf.Length - inLen, SocketFlags.None); }
                catch (SocketException) { return null; }
                if (got <= 0) return null;
                inLen += got;
            }
        }

        int ReadReply()
        {
            string line = ReadLine();
            if (line == null || line.Length < 3) return -1;
            Reply = line;
            int code;
            if (!int.TryParse(line.Substring(0, 3), out code)) return -1;
            if (line.Length > 3 && line[3] == '-')
            {
                string end = line.Substring(0, 3) + " ";
                do
                {
                    line = ReadLine();
                    if (line == null) return -1;
                } while (!line.StartsWith(end));
            }
            return code;
        }

        /// <summary>Sends one command; its reply code, -1 when the connection failed.</summary>
        public int Command(string text)
        {
            if (ctrl == null) return -1;
            byte[] b = Encoding.UTF8.GetBytes(text + "\r\n");
            try
            {
                int sent = 0;
                while (sent < b.Length) sent += ctrl.Send(b, sent, b.Length - sent, SocketFlags.None);
            }
            catch (SocketException) { return -1; }
            return ReadReply();
        }

        Socket Pasv()
        {
            if (Command("PASV") != 227) return null;
            Match m = Regex.Match(Reply, @"\((\d+),(\d+),(\d+),(\d+),(\d+),(\d+)\)");
            if (!m.Success) return null;
            // like Python's ftplib: the control connection's address, not the one in the reply
            return Connect(host, int.Parse(m.Groups[5].Value) * 256 + int.Parse(m.Groups[6].Value));
        }

        /// <summary>Lists path (CWD, then MLSD). code: -1 the connection failed; -2 the folder can't
        /// be opened (null returned); otherwise 0.</summary>
        public List<FtpEntry> List(string path, out int code)
        {
            code = Command("CWD " + path);
            if (code < 0) { code = -1; return null; }
            if (code / 100 != 2) { code = -2; return null; }
            Socket data = Pasv();
            if (data == null) { code = -1; return null; }
            int rc = Command("MLSD");
            if (rc < 0) { data.Close(); code = -1; return null; }
            if (rc / 100 != 1 && rc / 100 != 2) { data.Close(); code = -2; return null; }
            List<byte> all = new List<byte>();
            byte[] buf = new byte[65536];
            try
            {
                for (;;)
                {
                    int got = data.Receive(buf);
                    if (got <= 0) break;
                    for (int i = 0; i < got; i++) all.Add(buf[i]);
                    if (all.Count > 4 * 1024 * 1024) break;
                }
            }
            catch (SocketException) { }
            data.Close();
            if (rc / 100 == 1 && ReadReply() < 0) { code = -1; return null; }
            code = 0;
            List<FtpEntry> entries = new List<FtpEntry>();
            foreach (string raw in Encoding.UTF8.GetString(all.ToArray()).Split(new char[] { '\r', '\n' }, StringSplitOptions.RemoveEmptyEntries))
            {
                int sp = raw.IndexOf(' ');
                if (sp < 0) continue;
                string name = raw.Substring(sp + 1);
                if (name == "." || name == "..") continue;
                FtpEntry e = new FtpEntry();
                e.Name = name;
                bool skip = false;
                foreach (string fact in raw.Substring(0, sp).Split(';'))
                {
                    if (fact.StartsWith("type=", StringComparison.OrdinalIgnoreCase))
                    {
                        string t = fact.Substring(5);
                        if (t.Equals("cdir", StringComparison.OrdinalIgnoreCase) || t.Equals("pdir", StringComparison.OrdinalIgnoreCase)) skip = true;
                        e.Dir = t.Equals("dir", StringComparison.OrdinalIgnoreCase);
                    }
                    else if (fact.StartsWith("size=", StringComparison.OrdinalIgnoreCase))
                    {
                        long.TryParse(fact.Substring(5), out e.Size);
                    }
                }
                if (!skip) entries.Add(e);
            }
            return entries;
        }

        /// <summary>Uploads data to path: 0 done, -1 the connection failed, -2 refused.</summary>
        public int Store(string path, byte[] data)
        {
            Socket d = Pasv();
            if (d == null) return -1;
            int code = Command("STOR " + path);
            if (code < 0) { d.Close(); return -1; }
            if (code / 100 != 1) { d.Close(); return code / 100 == 2 ? 0 : -2; }
            try
            {
                int sent = 0;
                while (sent < data.Length) sent += d.Send(data, sent, data.Length - sent, SocketFlags.None);
                d.Shutdown(SocketShutdown.Send);
            }
            catch (SocketException) { }
            d.Close();
            code = ReadReply();
            return code < 0 ? -1 : code / 100 == 2 ? 0 : -2;
        }
    }
}
