// SPDX-License-Identifier: LGPL-2.1-or-later
// Prospero Sender Ultra: the receiver's "slipstream:" status fields. 0.45: the Quantum
// Slipstream button and its slipstream.pkg are gone (the button had been hidden since 0.22;
// the current Prospero Receiver App pkg carries the receiver and doesn't use slipstream).
// The status line is still read, so an older receiver that says "engaged" shows it.
using System.Text.RegularExpressions;

namespace PSUltra
{
    static class Slipstream
    {
        /// <summary>'engaged', 'waiting for the pkg', 'not engaged: ...' from a status line.</summary>
        public static string State(string line)
        {
            Match m = Regex.Match(line ?? "", "slipstream: ([^;]*)");
            return m.Success ? m.Groups[1].Value.Trim() : "";
        }

        /// <summary>The install requests the receiver has made ("slipstream asks N"; -1: not said).</summary>
        public static int Asks(string line)
        {
            Match m = Regex.Match(line ?? "", @"slipstream asks (\d+)");
            return m.Success ? int.Parse(m.Groups[1].Value) : -1;
        }
    }
}
