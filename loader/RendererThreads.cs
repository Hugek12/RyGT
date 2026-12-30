// FEAT-GT7-1311: the list of renderers on the Display page has Native (Multithreaded), which records the long passes with
// several threads (PERF-SGT-516, docs/dev/SEVERAL-RECORDERS.md). GT Sport's list is in GtsPages.cs. Kept as one of the game's variables, which the renderer reads
// and the Advanced page shows too; there 2 or 4 threads can be asked for as well.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Linq;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace RyGT
{
    static class RendererThreads
    {
        public const string Name = "SHADGT_RECORDERS";
        public const string One = "1", Several = "3";
        /// What a player of GT7 gets who never chose, with an NVIDIA card, on a monitor and with more than FewCores cores: three recorders took 0.5 ms (5 %) off a frame of 10.2 ms in a full race (Ryzen 7 7745HX, RTX 4070 Laptop,
        /// 30 Dec 2026), and were in no stretch of it clearly slower than one.
        public static readonly bool SeveralByDefault = true;
        /// Up to this many cores one thread stays the default and the lists advise against several: the game already fills them. Two players with 6 cores fell from
        /// about 50 to 30 fps when one renderer thread took a core for itself (FIX-GT7-165, rygt7 issue 41).
        public const int FewCores = 6;

        /// The sentence for it in both games' lists; cores = 0: they could not be counted.
        public static string Advice(int cores)
        {
            return cores > 0 && cores <= FewCores
                ? "Not advised here: your processor has " + cores + (cores == 1 ? " core" : " cores") + ", and the game already fills them; Native is likely faster. "
                : "Not advised with a processor of " + FewCores + " cores or fewer, which the game already fills. ";
        }

        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool GetLogicalProcessorInformationEx(int relationship, IntPtr buffer, ref uint length);

        /// The processor's cores, not its threads; 0 when Windows does not say.
        public static int Cores()
        {
            const int RelationProcessorCore = 0;
            uint length = 0;
            GetLogicalProcessorInformationEx(RelationProcessorCore, IntPtr.Zero, ref length);
            if (length == 0) return 0;
            IntPtr buffer = Marshal.AllocHGlobal((int)length);
            try
            {
                if (!GetLogicalProcessorInformationEx(RelationProcessorCore, buffer, ref length)) return 0;
                int cores = 0;
                for (int at = 0; at + 8 <= length; cores++) // one entry a core: what it is, its size, more
                {
                    int size = Marshal.ReadInt32(buffer, at + 4);
                    if (size <= 0) break;
                    at += size;
                }
                return cores;
            }
            finally { Marshal.FreeHGlobal(buffer); }
        }

        /// What was chosen, here or on the Advanced page, as the game takes it: the last one that is on. Null: nothing.
        public static bool? Chosen(IEnumerable<EnvVar> env)
        {
            bool? several = null;
            foreach (EnvVar entry in env)
            {
                if (!entry.Enabled || entry.Name != Name || string.IsNullOrEmpty(entry.Value)) continue;
                int threads;
                several = int.TryParse(entry.Value.Split(',')[0].Trim(), out threads) && threads > 1;
            }
            return several;
        }

        /// Without a choice. Several need an NVIDIA card and a monitor: the renderer has one otherwise, whatever it is asked for.
        public static bool Default(bool nvidia, int cores, IEnumerable<EnvVar> env)
        {
            return SeveralByDefault && nvidia && cores > FewCores && !VrDetail.ReadVr(env);
        }

        /// The value the game is started with; null: nothing is given to it (an entry of its own goes along by itself).
        public static string Started(bool nvidia, int cores, IEnumerable<EnvVar> env)
        {
            return Chosen(env) == null && Default(nvidia, cores, env) ? Several : null;
        }
    }

    partial class LoaderForm
    {
        /// Whether GT7 runs on an NVIDIA card; false when the cards cannot be listed.
        static bool OnNvidia(string uuid, int index)
        {
            try { return VulkanDevices.PlaysOnNvidia(VulkanDevices.Enumerate(), uuid ?? "", index); }
            catch { return false; }
        }

        /// At the start of GT7: the default goes along for who never chose one; a choice is one of the saved variables.
        static void StartWithThreads(System.Diagnostics.ProcessStartInfo start, string root, IEnumerable<EnvVar> env)
        {
            if (start.EnvironmentVariables.ContainsKey(RendererThreads.Name)) return; // set by hand around the launcher
            object index = GameSetting(root, "Vulkan", "gpu_id");
            string threads = RendererThreads.Started(OnNvidia(GameSetting(root, "Vulkan", "device_uuid") as string, index is int ? (int)index : -1), RendererThreads.Cores(), env);
            if (threads != null) start.EnvironmentVariables[RendererThreads.Name] = threads;
        }

        void AddRendererThreads(TableLayoutPanel page, TableLayoutPanel panel)
        {
            var renderer = new DarkComboBox { Name = "RendererThreads", DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat, AccessibleName = "Renderer" };
            bool nvidia = OnNvidia(ReadStringSetting("Vulkan", "device_uuid", ""), ReadIntSetting("Vulkan", "gpu_id", -1));
            int cores = RendererThreads.Cores();
            bool several = RendererThreads.Default(nvidia, cores, new EnvVar[0]);
            renderer.Items.AddRange(new object[] { "Native" + (several ? "" : " (default)"), "Native (Multithreaded)" + (several ? " (default)" : "") });
            panel.Controls.Add(new SettingRow("Renderer", renderer) { NoLine = true });
            var hint = Hint("Multithreaded: three processor threads draw the long parts of a picture together instead of one, for more pictures a second in races with many cars. " +
                            (nvidia ? "NVIDIA cards only, on a monitor; in a headset the game runs as with Native. " : "It needs an NVIDIA card: with this one the game runs as with Native. ") +
                            RendererThreads.Advice(cores) + "Takes effect when the game starts.");
            hint.Name = "RendererThreadsHint";
            panel.Controls.Add(hint);
            bool reading = false;
            Action read = delegate
            {
                reading = true;
                try
                {
                    var env = SettingsOf(GameKind.GT7).Env;
                    renderer.SelectedIndex = RendererThreads.Chosen(env) ?? RendererThreads.Default(nvidia, cores, env) ? 1 : 0;
                }
                finally { reading = false; }
            };
            read();
            page.VisibleChanged += delegate { if (page.Visible) read(); }; // the Advanced page may have changed it
            renderer.SelectedIndexChanged += delegate
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                VrDetail.Write(s.Env, RendererThreads.Name, renderer.SelectedIndex == 1 ? RendererThreads.Several : RendererThreads.One);
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
        }
    }
}
