// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra 0.45: copy, move and delete-to-Recycle-Bin on the PC through the
// Windows shell (SHFileOperation), with its progress, overwrite and error dialogs. This
// replaces Microsoft.VisualBasic.FileIO.FileSystem, which did the same through the same call.
using System;
using System.IO;
using System.Runtime.InteropServices;

namespace PSUltra
{
    static class ShellFiles
    {
        const uint FO_MOVE = 1, FO_COPY = 2, FO_DELETE = 3;
        const ushort FOF_SILENT = 0x0004, FOF_NOCONFIRMATION = 0x0010, FOF_ALLOWUNDO = 0x0040, FOF_NOCONFIRMMKDIR = 0x0200;

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct SHFILEOPSTRUCT
        {
            public IntPtr hwnd;
            public uint wFunc;
            [MarshalAs(UnmanagedType.LPWStr)] public string pFrom;
            [MarshalAs(UnmanagedType.LPWStr)] public string pTo;
            public ushort fFlags;
            [MarshalAs(UnmanagedType.Bool)] public bool fAnyOperationsAborted;
            public IntPtr hNameMappings;
            [MarshalAs(UnmanagedType.LPWStr)] public string lpszProgressTitle;
        }

        [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
        static extern int SHFileOperation(ref SHFILEOPSTRUCT op);

        /// <summary>Copies or moves a file to the full target path, with the shell's dialogs.
        /// Throws OperationCanceledException when the user cancels.</summary>
        public static void CopyOrMoveFile(string source, string target, bool move)
        {
            string from = Path.GetFullPath(source), to = Path.GetFullPath(target);
            EnsureParent(to);
            Run(move ? FO_MOVE : FO_COPY, FOF_NOCONFIRMMKDIR, from, to);
        }

        /// <summary>Copies or moves a folder so that it becomes the full target path. When the
        /// target folder exists already, the source's contents are merged into it.</summary>
        public static void CopyOrMoveDirectory(string source, string target, bool move)
        {
            string from = Path.GetFullPath(source).TrimEnd('\\'), to = Path.GetFullPath(target).TrimEnd('\\');
            EnsureParent(to);
            if (Directory.Exists(to))
            {
                // the shell would put the folder inside an existing target: copy its contents instead
                Run(move ? FO_MOVE : FO_COPY, FOF_NOCONFIRMMKDIR, Path.Combine(from, "*"), to);
                if (move && Directory.Exists(from) && Directory.GetFileSystemEntries(from).Length == 0) Directory.Delete(from, false);
            }
            else
            {
                Run(move ? FO_MOVE : FO_COPY, FOF_NOCONFIRMMKDIR, from, to);
            }
        }

        /// <summary>Sends a file or folder to the Recycle Bin, showing only error dialogs.</summary>
        public static void Recycle(string path)
        {
            string full = Path.GetFullPath(path).TrimEnd('\\');
            if (!File.Exists(full) && !Directory.Exists(full)) throw new FileNotFoundException("it is no longer there", full);
            Run(FO_DELETE, (ushort)(FOF_NOCONFIRMMKDIR | FOF_SILENT | FOF_NOCONFIRMATION | FOF_ALLOWUNDO), full, null);
        }

        static void EnsureParent(string target)
        {
            string parent = Path.GetDirectoryName(target);
            if (!string.IsNullOrEmpty(parent) && !Directory.Exists(parent)) Directory.CreateDirectory(parent);
        }

        static void Run(uint func, ushort flags, string from, string to)
        {
            SHFILEOPSTRUCT op = new SHFILEOPSTRUCT();
            op.hwnd = IntPtr.Zero;
            op.wFunc = func;
            op.pFrom = from + "\0";        // the marshaller adds the second terminating null
            op.pTo = to == null ? null : to + "\0";
            op.fFlags = flags;
            int result = SHFileOperation(ref op);
            if (op.fAnyOperationsAborted) throw new OperationCanceledException();
            if (result != 0) throw new IOException("the Windows shell could not finish (error 0x" + result.ToString("X") + ")");
        }
    }
}
