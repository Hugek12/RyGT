// FEAT-GT7-1311: the list of renderers on the Display page has Native (Multithreaded), which records the long passes with
// several threads (PERF-SGT-516, docs/dev/SEVERAL-RECORDERS.md). GT Sport's list is in GtsPages.cs. Kept as one of the game's variables, which the renderer reads
// and the Advanced page shows too; there 2 or 4 threads can be asked for as well.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Linq;
using System.Windows.Forms;

namespace RyGT
{
    static class RendererThreads
    {
        public const string Name = "SHADGT_RECORDERS";
        public const string One = "1", Several = "3";
        /// What a player gets who never chose, with an NVIDIA card and on a monitor.
        public static readonly bool SeveralByDefault = false;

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
        public static bool Default(bool nvidia, IEnumerable<EnvVar> env)
        {
            return SeveralByDefault && nvidia && !VrDetail.ReadVr(env);
        }

        /// The value the game is started with; null: nothing is given to it (an entry of its own goes along by itself).
        public static string Started(bool nvidia, IEnumerable<EnvVar> env)
        {
            return Chosen(env) == null && Default(nvidia, env) ? Several : null;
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
            string threads = RendererThreads.Started(OnNvidia(GameSetting(root, "Vulkan", "device_uuid") as string, index is int ? (int)index : -1), env);
            if (threads != null) start.EnvironmentVariables[RendererThreads.Name] = threads;
        }

        void AddRendererThreads(TableLayoutPanel page, TableLayoutPanel panel)
        {
            var renderer = new DarkComboBox { Name = "RendererThreads", DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat, AccessibleName = "Renderer" };
            bool nvidia = OnNvidia(ReadStringSetting("Vulkan", "device_uuid", ""), ReadIntSetting("Vulkan", "gpu_id", -1));
            bool several = RendererThreads.Default(nvidia, new EnvVar[0]);
            renderer.Items.AddRange(new object[] { "Native" + (several ? "" : " (default)"), "Native (Multithreaded)" + (several ? " (default)" : "") });
            panel.Controls.Add(new SettingRow("Renderer", renderer) { NoLine = true });
            var hint = Hint("Multithreaded: three processor threads draw the long parts of a picture together instead of one, for more pictures a second in races with many cars. " +
                            (nvidia ? "NVIDIA cards only, on a monitor; in a headset the game runs as with Native. " : "It needs an NVIDIA card: with this one the game runs as with Native. ") +
                            "Takes effect when the game starts.");
            hint.Name = "RendererThreadsHint";
            panel.Controls.Add(hint);
            bool reading = false;
            Action read = delegate
            {
                reading = true;
                try
                {
                    var env = SettingsOf(GameKind.GT7).Env;
                    renderer.SelectedIndex = RendererThreads.Chosen(env) ?? RendererThreads.Default(nvidia, env) ? 1 : 0;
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
