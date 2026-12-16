// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra 0.45: the PS5 payloads (launch-receiver.elf, and a
// receiver ELF if one is dropped in) are no longer carried inside the exe. They ship as plain
// files in a "payloads" folder beside it; the exe's own folder is looked in too.
using System;
using System.IO;

namespace PSUltra
{
    static class PayloadFiles
    {
        public const string FolderName = "payloads";

        /// <summary>Where a payload is looked for, in order: payloads\ beside the exe, then the exe's folder.</summary>
        public static string[] Candidates(string name)
        {
            string home = AppDomain.CurrentDomain.BaseDirectory;
            return new string[] { Path.Combine(Path.Combine(home, FolderName), name), Path.Combine(home, name) };
        }

        /// <summary>The first existing copy of a payload, or null.</summary>
        public static string Find(string name)
        {
            foreach (string path in Candidates(name))
            {
                try { if (File.Exists(path)) return path; }
                catch (Exception) { }
            }
            return null;
        }

        /// <summary>The bytes of a payload, or null when no copy can be found or read.</summary>
        public static byte[] Read(string name, out string source)
        {
            source = "";
            string path = Find(name);
            if (path == null) return null;
            try
            {
                byte[] data = File.ReadAllBytes(path);
                source = path;
                return data;
            }
            catch (Exception) { return null; }
        }

        public static byte[] Read(string name)
        {
            string source;
            return Read(name, out source);
        }
    }
}
