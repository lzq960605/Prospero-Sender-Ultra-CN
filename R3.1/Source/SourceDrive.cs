// Prospero Sender Ultra 0.38: whether a file's drive is a hard disk (one that pays for every seek).
// A send reads a large file on many connections at once, each at its own offset: fine on an SSD,
// but a hard disk's head then jumps between them and a 150-250 MB/s disk gives ~120 (2026-11-28).
// For such a drive the engine reads one piece at a time, front to back.
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace PSUltra
{
    static class SourceDrive
    {
        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security, uint creation, uint flags, IntPtr template);

        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(SafeFileHandle device, uint code, byte[] input, int inputSize, byte[] output, int outputSize,
                                           out int returned, IntPtr overlapped);

        static readonly Dictionary<string, bool> known = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase);

        /// <summary>True when Windows says the drive holding path has a seek penalty (a hard disk). False for an
        /// SSD, a network share, or whenever it can't be asked.</summary>
        public static bool SeekPenalty(string path)
        {
            string root;
            try { root = Path.GetPathRoot(Path.GetFullPath(path)); }
            catch (Exception) { return false; }
            if (string.IsNullOrEmpty(root) || root.Length < 2 || root[1] != ':') return false;     // \\server\share: not known
            string letter = root.Substring(0, 2);
            lock (known)
            {
                bool answer;
                if (known.TryGetValue(letter, out answer)) return answer;
                answer = Ask(letter);
                known[letter] = answer;
                return answer;
            }
        }

        static bool Ask(string letter)
        {
            try
            {
                // access 0: only to ask about the device; share read|write; OPEN_EXISTING
                using (SafeFileHandle h = CreateFile(@"\\.\" + letter, 0, 3, IntPtr.Zero, 3, 0, IntPtr.Zero))
                {
                    if (h == null || h.IsInvalid) return false;
                    byte[] query = new byte[12];          // STORAGE_PROPERTY_QUERY: PropertyId, QueryType (0: standard), 1 byte more
                    query[0] = 7;                         // StorageDeviceSeekPenaltyProperty
                    byte[] answer = new byte[12];         // DEVICE_SEEK_PENALTY_DESCRIPTOR: Version, Size, IncursSeekPenalty
                    int returned;
                    if (!DeviceIoControl(h, 0x002D1400, query, query.Length, answer, answer.Length, out returned, IntPtr.Zero)) return false;
                    return returned >= 9 && answer[8] != 0;
                }
            }
            catch (Exception) { return false; }
        }
    }
}
