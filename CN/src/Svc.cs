// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra: the receiver's service port (TCP 9031, receiver 67+): folder
// listings and deletes done on the PS5 itself. Ported from pw_svc.py; the wire format
// is in mux_receiver/svc_port.c. A request: "PWS1", op (u8), body length (u32 LE), body.
using System;
using System.Collections.Generic;
using System.IO;
using System.Net.Sockets;
using System.Text;

namespace PSUltra
{
    class RemoteEntry
    {
        public string Name;
        public bool IsDir;
        public bool IsLink;
        public long Size;
        public DateTime Modified;
    }

    class Svc : IDisposable
    {
        const byte OpDelete = 1, OpList = 2, OpRead = 3, OpWrite = 4, OpDrive = 5;
        const byte OpRename = 7, OpCopy = 8, OpCopyStat = 9, OpReadAt = 10;     // receiver 86 (file_ops.c)
        public const int Moved = 1, Absent = 2, DeletedInPlace = 3;

        Socket sock;

        public Svc(string host)
        {
            try
            {
                sock = Proto.Connect(null, host, Proto.SvcPort, 3000);
                sock.ReceiveTimeout = 60000;
                sock.SendTimeout = 60000;
            }
            catch (Exception e)
            {
                throw new IOException("the PS5's service port (" + host + ":" + Proto.SvcPort + ") doesn't answer: " + e.Message);
            }
        }

        public void SetTimeout(int ms)
        {
            if (sock == null) return;
            sock.ReceiveTimeout = ms;
            sock.SendTimeout = ms;
        }

        public void Dispose()
        {
            Proto.Close(sock);
            sock = null;
        }

        void Ask(byte op, byte[] body)
        {
            byte[] head = new byte[9];
            head[0] = (byte)'P'; head[1] = (byte)'W'; head[2] = (byte)'S'; head[3] = (byte)'1';
            head[4] = op;
            Proto.Put32(head, 5, (uint)body.Length);
            Proto.SendAll(sock, head, head.Length);
            Proto.SendAll(sock, body, body.Length);
        }

        byte[] Take(int n)
        {
            byte[] data = new byte[n];
            Proto.ReadAll(sock, data, n);
            return data;
        }

        /// <summary>An answer's bytes: raw size (u32), packed size (u32; equal: not packed), the data.</summary>
        byte[] Packed()
        {
            byte[] head = Take(8);
            int raw = (int)Proto.Get32(head, 0);
            int packed = (int)Proto.Get32(head, 4);
            if (raw < 0 || packed < 0 || raw > (256 << 20) || packed > (256 << 20))
                throw new IOException("a bad answer from the service port");
            byte[] data = Take(packed);
            if (packed == raw) return data;
            byte[] plain = new byte[raw];
            if (!Lz4.Decompress(data, packed, plain, raw))
                throw new IOException("a bad LZ4 block from the service port");
            return plain;
        }

        /// <summary>Each folder's entries; null for one the PS5 couldn't open.</summary>
        public Dictionary<string, List<RemoteEntry>> ListMany(IList<string> folders)
        {
            MemoryStream body = new MemoryStream();
            foreach (string folder in folders)
            {
                byte[] b = Encoding.UTF8.GetBytes(folder);
                body.Write(b, 0, b.Length);
                body.WriteByte(0);
            }
            Ask(OpList, body.ToArray());
            string text = Encoding.UTF8.GetString(Packed());
            Dictionary<string, List<RemoteEntry>> result = new Dictionary<string, List<RemoteEntry>>();
            List<RemoteEntry> current = null;
            foreach (string line in text.Split('\n'))
            {
                string[] parts = line.Split('\t');
                if (parts.Length == 3 && parts[0] == "D")
                {
                    current = parts[1] == "0" ? new List<RemoteEntry>() : null;
                    result[parts[2]] = current;
                }
                else if (parts.Length >= 4 && current != null && (parts[0] == "f" || parts[0] == "d" || parts[0] == "l"))
                {
                    RemoteEntry e = new RemoteEntry();
                    e.IsDir = parts[0] == "d";
                    e.IsLink = parts[0] == "l";
                    long.TryParse(parts[1], out e.Size);
                    long seconds;
                    long.TryParse(parts[2], out seconds);
                    try { e.Modified = new DateTime(1970, 1, 1, 0, 0, 0, DateTimeKind.Utc).AddSeconds(seconds).ToLocalTime(); }
                    catch (Exception) { e.Modified = DateTime.MinValue; }
                    e.Name = string.Join("\t", parts, 3, parts.Length - 3);
                    current.Add(e);
                }
            }
            return result;
        }

        /// <summary>A file's bytes: all of it (tail 0) or its last tail bytes; the receiver gives 64 MB
        /// at most. null: the PS5 could not open it (it isn't there).</summary>
        public byte[] Read(string path, int tail)
        {
            Ask(OpRead, Encoding.UTF8.GetBytes(tail + "\t" + path + "\0"));
            int count = (int)Proto.Get32(Take(4), 0);
            byte[] found = null;
            for (int i = 0; i < count; i++)
            {
                byte[] head = Take(22);                       // path length, errno, size, where the data starts
                int nameLength = head[0] | head[1] << 8;
                int error = (int)Proto.Get32(head, 2);
                Take(nameLength);
                byte[] data = Packed();
                if (i == 0 && error == 0) found = data;
            }
            return found;
        }

        /// <summary>Writes a .conf in /data/prospero-sender, whole (the receiver writes it beside and renames).</summary>
        public bool Write(string path, byte[] data)
        {
            byte[] name = Encoding.UTF8.GetBytes(path);
            byte[] body = new byte[name.Length + 1 + data.Length];
            Buffer.BlockCopy(name, 0, body, 0, name.Length);
            Buffer.BlockCopy(data, 0, body, name.Length + 1, data.Length);
            Ask(OpWrite, body);
            return Take(1)[0] == 1;
        }

        public List<RemoteEntry> ListOne(string folder)
        {
            Dictionary<string, List<RemoteEntry>> all = ListMany(new string[] { folder });
            List<RemoteEntry> found;
            if (!all.TryGetValue(folder, out found) || found == null)
                throw new IOException("the PS5 can't open " + folder);
            return found;
        }

        // ---- receiver 86: rename, copy on the PS5, read a file from any offset. An older receiver
        // closes the connection on these, so ask only when the receiver is 86 or newer.

        static byte[] Two(string a, string b)
        {
            byte[] x = Encoding.UTF8.GetBytes(a), y = Encoding.UTF8.GetBytes(b);
            byte[] body = new byte[x.Length + 1 + y.Length + 1];
            Buffer.BlockCopy(x, 0, body, 0, x.Length);
            Buffer.BlockCopy(y, 0, body, x.Length + 1, y.Length);
            return body;
        }

        /// <summary>Renames (or moves within one drive) on the PS5: 0, or the PS5's error number.</summary>
        public int Rename(string from, string to)
        {
            Ask(OpRename, Two(from, to));
            return (int)Proto.Get32(Take(4), 0);
        }

        /// <summary>Starts a copy of a file or folder on the PS5 itself (one at a time): 0 when it
        /// started, with what there is to copy; else the PS5's error number.</summary>
        public int CopyStart(string from, string to, out long files, out long bytes)
        {
            Ask(OpCopy, Two(from, to));
            byte[] a = Take(16);
            files = Proto.Get32(a, 4);
            bytes = (long)Proto.Get64(a, 8);
            return (int)Proto.Get32(a, 0);
        }

        /// <summary>The PS5's copy: 0 none yet, 1 copying, 2 done, 3 failed (error), 4 cancelled.</summary>
        public int CopyStat(bool cancel, out int error, out long files, out long totalFiles, out long bytes, out long total)
        {
            Ask(OpCopyStat, cancel ? Encoding.UTF8.GetBytes("cancel") : new byte[0]);
            byte[] a = Take(29);
            error = (int)Proto.Get32(a, 1);
            files = Proto.Get32(a, 5);
            totalFiles = Proto.Get32(a, 9);
            bytes = (long)Proto.Get64(a, 13);
            total = (long)Proto.Get64(a, 21);
            return a[0];
        }

        /// <summary>Up to length bytes of a PS5 file from offset (64 MB at most a request): 0 and the
        /// bytes (fewer at the file's end, none past it), or the PS5's error number.</summary>
        public int ReadAt(string path, long offset, int length, out long size, out byte[] data)
        {
            Ask(OpReadAt, Encoding.UTF8.GetBytes(offset + "\t" + length + "\t" + path));
            byte[] a = Take(16);
            size = (long)Proto.Get64(a, 4);
            long got = Proto.Get32(a, 12);
            if (got > (64L << 20)) throw new IOException("a bad answer from the service port");
            data = Take((int)got);
            return (int)Proto.Get32(a, 0);
        }

        /// <summary>0.33: one of the receiver's drive ops, "op\t0\targ" (receiver 83+: linst, llink; receiver
        /// 91: finst, fstat): the PS5's error number, and the answer's two numbers.</summary>
        public int Drive(string op, string arg, out uint a, out uint b)
        {
            Ask(OpDrive, Encoding.UTF8.GetBytes(op + "\t0\t" + arg));
            byte[] r = Take(12);
            a = Proto.Get32(r, 4);
            b = Proto.Get32(r, 8);
            return (int)Proto.Get32(r, 0);
        }

        /// <summary>0.39 (stream verify v1): the PS5 writes what it still holds, reads back what the stream wrote in
        /// bytes [from, to) of the pkg (0, 0: its whole body) and adds to ranges each {offset, length} that is missing
        /// or wrong on its drive. badPieces: how many 64 KB pieces that is (it can be more than the ranges cover: ask
        /// again after sending those). Returns the PS5's error: 0 checked, 9 no stream is open (a receiver that
        /// has the check), 1 / 22 / 45 a receiver without it. May take minutes: set the timeout first.</summary>
        public int Verify(long from, long to, List<long[]> ranges, out uint badPieces)
        {
            Ask(OpDrive, Encoding.UTF8.GetBytes("dverify\t0\t" + from + ":" + to));
            byte[] r = Take(12);
            int error = (int)Proto.Get32(r, 0);
            uint count = Proto.Get32(r, 4);
            badPieces = Proto.Get32(r, 8);
            if (error != 0) return error;
            if (count > 65536) throw new IOException("a bad answer from the service port");
            if (count == 0) return 0;
            byte[] data = Take((int)count * 16);
            for (int i = 0; i < (int)count; i++)
                ranges.Add(new long[] { BitConverter.ToInt64(data, i * 16), BitConverter.ToInt64(data, i * 16 + 8) });
            return 0;
        }

        /// <summary>0.37 (drive space v1): free and total bytes of the PS5 drive that holds path, or false
        /// when the receiver can't say (an older one answers "statfs" with EPERM or EINVAL).</summary>
        public bool Space(string path, out long free, out long total)
        {
            uint a, b;
            int error = Drive("statfs", path, out a, out b);
            free = (long)a << 20;
            total = (long)b << 20;
            return error == 0 && b > 0;
        }

        /// <summary>0.57: read-only PS5 CPU temperature and M.2 NVMe SMART temperature/wear.</summary>
        public bool Health(out int cpuC, out int m2C, out int m2Used)
        {
            cpuC = -1; m2C = -1; m2Used = -1;
            uint a, b;
            int error = Drive("health", "/", out a, out b);
            if (error != 0) return false;
            if (a != 0xFFFFFFFFu && a > 0 && a < 150) cpuC = (int)a;
            if (b != 0xFFFFFFFFu)
            {
                int tc = (int)(b & 0xFFFFu);
                if (tc > 0 && tc < 150) { m2C = tc; m2Used = (int)((b >> 16) & 0xFFu); }
            }
            return cpuC > 0 || m2C > 0;
        }

        /// <summary>The PS5's error number in words (FreeBSD's numbers).</summary>
        public static string Why(int error)
        {
            switch (error)
            {
                case 1: return "the receiver only works inside a drive's folders (for example /data/<folder>/<item> or /mnt/ext1/<folder>/<folder>/<item>), never at a drive's top level";
                case 2: return "it isn't there any more";
                case 13: return "the PS5 doesn't allow it there";
                case 16: return "the PS5 is busy with another copy";
                case 17: return "something with that name is already there";
                case 18: return "that is on another drive: copy it there, then delete the original";
                case 21: return "that is a folder";
                case 22: return "the PS5 didn't accept the request (a folder can't be copied into itself)";
                case 28: return "the drive is full";
                case 30: return "the drive is read-only";
                case 45: return "this receiver can't do that (it needs Prospero Receiver App 0.15 or newer)";
                case 63: return "the name is too long";
                case 66: return "the folder isn't empty";
                case 85: return "cancelled";
                case 86: return "what was written didn't read back as it was sent";
                case 78: return "the receiver couldn't load Sony's installer (the status line says why)";
                default: return "the PS5 reported error " + error;
            }
        }

        /// <summary>Deletes a file or folder on the PS5. status: Moved (into the drive's trash, emptied
        /// in the background), Absent, DeletedInPlace, or 0 with a message (not deleted).</summary>
        public int Delete(string path, out long files, out long bytes, out string message)
        {
            Ask(OpDelete, Encoding.UTF8.GetBytes(path));
            byte[] head = Take(15);
            int status = head[0];
            files = Proto.Get32(head, 1);
            bytes = (long)Proto.Get64(head, 5);
            int length = head[13] | head[14] << 8;
            message = length > 0 ? Encoding.UTF8.GetString(Take(length)) : "";
            return status;
        }
    }
}
