using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Text;
using System.Windows.Forms;

internal static class ConfigBlock
{
    internal const int BlockBytes = 4096;
    internal const int HeaderBytes = 24;
    internal const int MaxPayload = BlockBytes - HeaderBytes;
    internal const uint FormatVersion = 1;

    internal static readonly string[] KeyOrder = new string[]
    {
        "Enabled", "Mode", "Priority", "MinHeapMB", "MaxHeapMB",
        "LogSetPriority", "LogCreate", "LogResources", "LogFlush", "ForcePriority",
        "MaxStreamChunks", "StreamTrace", "Telemetry", "GpuVramGB", "PoolMode",
        "PoolInitialUnits", "PoolChunkUnits", "PoolLimitUnits",
        "UploadBoundsGuard", "UploadBatchSubmit", "VideoReleaseGuard",
        "StreamingFenceYield", "LoaderPriorityBoost", "WorkerThreadUnlock",
        "ElideEmptyCopySignals", "LodDistanceScale"
    };

    internal static readonly string[] BoolKeys = new string[]
    {
        "Enabled", "LogSetPriority", "LogCreate", "LogResources", "LogFlush",
        "ForcePriority", "StreamTrace", "Telemetry", "UploadBoundsGuard",
        "UploadBatchSubmit", "VideoReleaseGuard", "StreamingFenceYield",
        "LoaderPriorityBoost", "WorkerThreadUnlock", "ElideEmptyCopySignals"
    };

    internal static readonly string[] Modes = new string[]
    { "log", "high_stream", "high_large", "high_default", "high_all" };

    internal static readonly string[] Priorities = new string[]
    { "high", "maximum", "normal", "low", "minimum" };

    internal static readonly string[] PoolModes = new string[]
    { "auto", "fixed", "stock" };

    internal static Dictionary<string, string> DefaultValues()
    {
        Dictionary<string, string> d = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        d["Enabled"] = "true";
        d["Mode"] = "high_large";
        d["Priority"] = "high";
        d["MinHeapMB"] = "192";
        d["MaxHeapMB"] = "4096";
        d["LogSetPriority"] = "true";
        d["LogCreate"] = "true";
        d["LogResources"] = "false";
        d["LogFlush"] = "true";
        d["ForcePriority"] = "false";
        d["MaxStreamChunks"] = "-1";
        d["StreamTrace"] = "false";
        d["Telemetry"] = "true";
        d["GpuVramGB"] = "0";
        d["PoolMode"] = "auto";
        d["PoolInitialUnits"] = "0";
        d["PoolChunkUnits"] = "0";
        d["PoolLimitUnits"] = "128";
        d["UploadBoundsGuard"] = "true";
        d["UploadBatchSubmit"] = "false";
        d["VideoReleaseGuard"] = "false";
        d["StreamingFenceYield"] = "true";
        d["LoaderPriorityBoost"] = "true";
        d["WorkerThreadUnlock"] = "false";
        d["ElideEmptyCopySignals"] = "false";
        d["LodDistanceScale"] = "1.0";
        return d;
    }

    internal static uint Crc32(byte[] data)
    {
        uint crc = 0xFFFFFFFFu;
        for (int i = 0; i < data.Length; i++)
        {
            crc ^= data[i];
            for (int b = 0; b < 8; b++)
            {
                uint mask = (uint)(-(int)(crc & 1u));
                crc = (crc >> 1) ^ (0xEDB88320u & mask);
            }
        }
        return ~crc;
    }

    internal static void WriteU32(byte[] buffer, int offset, uint value)
    {
        buffer[offset] = (byte)(value & 0xFFu);
        buffer[offset + 1] = (byte)((value >> 8) & 0xFFu);
        buffer[offset + 2] = (byte)((value >> 16) & 0xFFu);
        buffer[offset + 3] = (byte)((value >> 24) & 0xFFu);
    }

    internal static uint ReadU32(byte[] buffer, int offset)
    {
        return (uint)buffer[offset] | ((uint)buffer[offset + 1] << 8)
            | ((uint)buffer[offset + 2] << 16) | ((uint)buffer[offset + 3] << 24);
    }

    internal static byte[] BuildBlock(Dictionary<string, string> values)
    {
        Dictionary<string, string> merged = DefaultValues();
        if (values != null)
        {
            foreach (KeyValuePair<string, string> kv in values)
            {
                if (merged.ContainsKey(kv.Key) && kv.Value != null) merged[kv.Key] = kv.Value;
            }
        }
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < KeyOrder.Length; i++)
        {
            string key = KeyOrder[i];
            sb.Append(key).Append('=').Append(merged[key]).Append('\n');
        }
        byte[] payload = new UTF8Encoding(false).GetBytes(sb.ToString());
        if (payload.Length > MaxPayload) throw new ArgumentException("Configuration block payload is too large.");
        byte[] block = new byte[BlockBytes];
        byte[] magic = Encoding.ASCII.GetBytes("AOT3CFG1");
        Buffer.BlockCopy(magic, 0, block, 0, magic.Length);
        WriteU32(block, 8, FormatVersion);
        WriteU32(block, 12, (uint)payload.Length);
        WriteU32(block, 16, Crc32(payload));
        WriteU32(block, 20, 0);
        Buffer.BlockCopy(payload, 0, block, HeaderBytes, payload.Length);
        return block;
    }

    internal static bool TryValidateBlock(byte[] dllBytes, out Dictionary<string, string> values, out string error)
    {
        values = DefaultValues();
        error = null;
        if (dllBytes == null || dllBytes.Length < BlockBytes)
        {
            error = "DLL is too small to contain the configuration block.";
            return false;
        }
        int offset = dllBytes.Length - BlockBytes;
        byte[] magic = Encoding.ASCII.GetBytes("AOT3CFG1");
        for (int i = 0; i < magic.Length; i++)
        {
            if (dllBytes[offset + i] != magic[i])
            {
                error = "Embedded configuration block not found in XINPUT1_4.dll (old or incompatible DLL).";
                return false;
            }
        }
        if (ReadU32(dllBytes, offset + 8) != FormatVersion)
        {
            error = "Unsupported embedded configuration version.";
            return false;
        }
        uint payloadLen = ReadU32(dllBytes, offset + 12);
        if (payloadLen > (uint)MaxPayload)
        {
            error = "Embedded configuration length is invalid.";
            return false;
        }
        if (ReadU32(dllBytes, offset + 20) != 0)
        {
            error = "Embedded configuration reserved field is invalid.";
            return false;
        }
        byte[] payload = new byte[payloadLen];
        Buffer.BlockCopy(dllBytes, offset + HeaderBytes, payload, 0, (int)payloadLen);
        if (Crc32(payload) != ReadU32(dllBytes, offset + 16))
        {
            error = "Embedded configuration checksum mismatch.";
            return false;
        }
        string text = Encoding.UTF8.GetString(payload);
        string[] lines = text.Split('\n');
        for (int i = 0; i < lines.Length; i++)
        {
            string line = lines[i].Trim('\r', ' ', '\t');
            if (line.Length == 0 || line[0] == ';' || line[0] == '#') continue;
            int eq = line.IndexOf('=');
            if (eq <= 0) continue;
            string key = line.Substring(0, eq).Trim(' ', '\t');
            string value = line.Substring(eq + 1).Trim(' ', '\t');
            string matched = FindKey(key);
            if (matched != null) values[matched] = value;
        }
        return true;
    }

    internal static string FindKey(string key)
    {
        for (int i = 0; i < KeyOrder.Length; i++)
        {
            if (string.Equals(KeyOrder[i], key, StringComparison.OrdinalIgnoreCase)) return KeyOrder[i];
        }
        return null;
    }

    internal static bool TryParseBool(string text, out bool result)
    {
        result = false;
        if (text == null) return false;
        string v = text.Trim().ToLowerInvariant();
        if (v == "true" || v == "yes" || v == "on" || v == "1") { result = true; return true; }
        if (v == "false" || v == "no" || v == "off" || v == "0") { result = false; return true; }
        return false;
    }

    internal static bool ValidateValues(Dictionary<string, string> values, out string error)
    {
        error = null;
        if (values == null) { error = "No configuration values."; return false; }
        for (int i = 0; i < BoolKeys.Length; i++)
        {
            string key = BoolKeys[i];
            if (!values.ContainsKey(key)) { error = "Missing key: " + key; return false; }
            bool ignored;
            if (!TryParseBool(values[key], out ignored)) { error = key + " must be true or false."; return false; }
        }
        if (!values.ContainsKey("Mode") || Array.IndexOf(Modes, values["Mode"].Trim().ToLowerInvariant()) < 0)
        { error = "Mode must be one of: log, high_stream, high_large, high_default, high_all."; return false; }
        if (!values.ContainsKey("Priority") || Array.IndexOf(Priorities, values["Priority"].Trim().ToLowerInvariant()) < 0)
        { error = "Priority must be one of: high, maximum, normal, low, minimum."; return false; }
        if (!values.ContainsKey("PoolMode") || Array.IndexOf(PoolModes, values["PoolMode"].Trim().ToLowerInvariant()) < 0)
        { error = "PoolMode must be auto, fixed or stock."; return false; }
        string[] uintKeys = new string[] { "MinHeapMB", "MaxHeapMB", "PoolInitialUnits", "PoolChunkUnits", "PoolLimitUnits" };
        for (int i = 0; i < uintKeys.Length; i++)
        {
            string key = uintKeys[i];
            uint parsed;
            if (!values.ContainsKey(key) || !uint.TryParse(values[key].Trim(), NumberStyles.None, CultureInfo.InvariantCulture, out parsed))
            { error = key + " must be a non-negative integer."; return false; }
            if (key.StartsWith("Pool", StringComparison.Ordinal) && parsed > 2147483647u)
            { error = key + " is too large."; return false; }
        }
        uint gpuVram;
        if (!values.ContainsKey("GpuVramGB") ||
            !uint.TryParse(values["GpuVramGB"].Trim(), NumberStyles.None, CultureInfo.InvariantCulture, out gpuVram) ||
            Array.IndexOf(VramGBChoices, gpuVram) < 0)
        { error = "GpuVramGB must be a VRAM choice from the dropdown (or 0 for not set)."; return false; }
        uint minHeap = uint.Parse(values["MinHeapMB"].Trim(), CultureInfo.InvariantCulture);
        uint maxHeap = uint.Parse(values["MaxHeapMB"].Trim(), CultureInfo.InvariantCulture);
        if (minHeap < 16u || minHeap > 65536u)
        { error = "MinHeapMB must be between 16 and 65536 MiB."; return false; }
        if (maxHeap < 16u || maxHeap > 65536u)
        { error = "MaxHeapMB must be between 16 and 65536 MiB."; return false; }
        if (minHeap > maxHeap)
        { error = "MinHeapMB must not be greater than MaxHeapMB."; return false; }
        int maxChunks;
        if (!values.ContainsKey("MaxStreamChunks") ||
            !int.TryParse(values["MaxStreamChunks"].Trim(), NumberStyles.AllowLeadingSign, CultureInfo.InvariantCulture, out maxChunks) ||
            maxChunks < -1)
        { error = "MaxStreamChunks must be -1 or a non-negative integer."; return false; }
        const NumberStyles lodStyle = NumberStyles.AllowLeadingSign | NumberStyles.AllowDecimalPoint;
        double lod;
        if (!values.ContainsKey("LodDistanceScale") ||
            !double.TryParse(values["LodDistanceScale"].Trim(), lodStyle, CultureInfo.InvariantCulture, out lod) ||
            double.IsNaN(lod) || double.IsInfinity(lod) || lod < 0.5 || lod > 2.0)
        { error = "LodDistanceScale must be a plain decimal number between 0.5 and 2.0."; return false; }
        return true;
    }

    internal static bool IsDefaultConfiguration(Dictionary<string, string> values)
    {
        if (values == null) return false;
        Dictionary<string, string> defaults = DefaultValues();
        for (int i = 0; i < KeyOrder.Length; i++)
        {
            string key = KeyOrder[i];
            string value;
            if (!values.TryGetValue(key, out value) || value == null) return false;
            if (!string.Equals(value.Trim(), defaults[key], StringComparison.OrdinalIgnoreCase)) return false;
        }
        return true;
    }

    internal static readonly uint[] VramGBChoices = new uint[]
    {
        0, 1, 2, 3, 4, 6, 8, 10, 11, 12, 16, 20, 24, 32, 40, 48, 64, 80, 96
    };

    internal sealed class VramRecommendation
    {
        internal readonly string TierLabel;
        internal readonly uint PoolLimitUnits;
        internal readonly string TableNotes;
        internal readonly string PanelText;

        internal VramRecommendation(string tierLabel, uint poolLimitUnits, string tableNotes, string panelText)
        {
            TierLabel = tierLabel;
            PoolLimitUnits = poolLimitUnits;
            TableNotes = tableNotes;
            PanelText = panelText;
        }
    }

    internal static string VramChoiceLabel(uint vramGB)
    {
        if (vramGB == 0u) return "Not set (use runtime DXGI budget)";
        return vramGB.ToString(CultureInfo.InvariantCulture) + " GB";
    }

    internal static VramRecommendation GetVramRecommendation(uint vramGB)
    {
        if (vramGB == 0u) return null;
        if (vramGB <= 4u)
            return new VramRecommendation("4 GB and below", 64u,
                "Only after checking limitUnits in the log; Auto keeps the low stock pool",
                "4 GB class: selecting this sets Auto with PoolLimitUnits 64 below. Auto keeps the low stock pool; 64 is an optional Fixed cap after checking limitUnits in AOT3VRAMFix.log.");
        if (vramGB <= 6u)
            return new VramRecommendation("6 GB", 112u,
                "Matches the stock 112-unit tier",
                "6 GB class: selecting this sets Auto with PoolLimitUnits 112 below. Auto keeps the stock 112-unit tier.");
        if (vramGB <= 8u)
            return new VramRecommendation("8 GB", 128u,
                "Auto caps clean stock 160 -> 128 units (2,008 MiB)",
                "8 GB class: selecting this sets Auto with PoolLimitUnits 128 below. Auto caps the clean 160-unit tier at 128 units (2,008 MiB).");
        if (vramGB <= 11u)
            return new VramRecommendation("10-11 GB", 160u,
                "Optional trim cap; check limitUnits in the log",
                "10-11 GB class: selecting this sets Auto with PoolLimitUnits 160 below. Auto keeps the stock tier; check limitUnits in AOT3VRAMFix.log (160 is an optional trim cap).");
        if (vramGB <= 15u)
            return new VramRecommendation("12 GB", 256u,
                "Auto keeps stock 288; 256 is an optional lower cap",
                "12 GB class: selecting this sets Auto with PoolLimitUnits 256 below. Auto keeps the stock 288-unit tier; 256 is an optional lower cap.");
        if (vramGB <= 19u)
            return new VramRecommendation("16 GB", 320u,
                "Auto keeps stock 384; 320 is an optional lower cap",
                "16 GB class: selecting this sets Auto with PoolLimitUnits 320 below. Auto keeps the stock 384-unit tier; 320 is an optional lower cap.");
        return new VramRecommendation("20 GB and above", 384u,
            "Keeps the top stock 384-unit tier; no cap needed",
            "20 GB and above: selecting this sets Auto with PoolLimitUnits 384 below. Auto keeps the top stock 384-unit tier; no cap is needed.");
    }

    internal static List<VramRecommendation> VramInfoRows()
    {
        List<VramRecommendation> rows = new List<VramRecommendation>();
        uint[] reps = new uint[] { 4u, 6u, 8u, 10u, 12u, 16u, 20u };
        for (int i = 0; i < reps.Length; i++) rows.Add(GetVramRecommendation(reps[i]));
        return rows;
    }

    internal static string RecommendedPresetText(uint vramGB)
    {
        VramRecommendation rec = GetVramRecommendation(vramGB);
        if (rec == null)
            return "Select your GPU VRAM from the dropdown to fill the recommended pool values below. Auto mode works without it.";
        return rec.PanelText;
    }

    internal static int ImportLegacyIni(string path, Dictionary<string, string> values)
    {
        if (values == null || !File.Exists(path)) return 0;
        int imported = 0;
        bool inGeneral = false;
        try
        {
            string[] lines = File.ReadAllLines(path);
            for (int i = 0; i < lines.Length; i++)
            {
                string line = lines[i].Trim();
                if (line.Length == 0 || line[0] == ';' || line[0] == '#') continue;
                if (line[0] == '[')
                {
                    inGeneral = string.Equals(line, "[General]", StringComparison.OrdinalIgnoreCase);
                    continue;
                }
                if (!inGeneral) continue;
                int eq = line.IndexOf('=');
                if (eq <= 0) continue;
                string key = line.Substring(0, eq).Trim();
                string value = line.Substring(eq + 1).Trim();
                string matched = FindKey(key);
                if (matched != null)
                {
                    values[matched] = value;
                    imported++;
                }
            }
        }
        catch
        {
            return -1;
        }
        return imported;
    }

    internal static bool TryReadDll(string path, out Dictionary<string, string> values, out string error)
    {
        values = DefaultValues();
        error = null;
        try
        {
            byte[] data = File.ReadAllBytes(path);
            return TryValidateBlock(data, out values, out error);
        }
        catch (Exception ex)
        {
            error = ex.Message;
            return false;
        }
    }

    internal static bool TryWriteDll(string path, Dictionary<string, string> values, out string error)
    {
        error = null;
        if (!ValidateValues(values, out error)) return false;
        byte[] block;
        try
        {
            block = BuildBlock(values);
        }
        catch (Exception ex)
        {
            error = ex.Message;
            return false;
        }
        byte[] existing;
        try
        {
            existing = File.ReadAllBytes(path);
        }
        catch (Exception ex)
        {
            error = "Cannot read XINPUT1_4.dll. Close AOT3.exe, clear read-only attributes, or check folder permissions. Detail: " + ex.Message;
            return false;
        }
        Dictionary<string, string> existingValues;
        string existingError;
        if (!TryValidateBlock(existing, out existingValues, out existingError))
        {
            error = existingError;
            return false;
        }
        Buffer.BlockCopy(block, 0, existing, existing.Length - BlockBytes, BlockBytes);
        string dir = Path.GetDirectoryName(path);
        if (string.IsNullOrEmpty(dir)) dir = ".";
        string tempPath = Path.Combine(dir, Path.GetFileName(path) + ".tmp-" + Guid.NewGuid().ToString("N"));
        try
        {
            using (FileStream temp = new FileStream(tempPath, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                temp.Write(existing, 0, existing.Length);
                temp.Flush(true);
            }
            File.Replace(tempPath, path, null, true);
            return true;
        }
        catch (Exception ex)
        {
            error = "Cannot save XINPUT1_4.dll. Close AOT3.exe, clear read-only attributes, or check folder permissions. Detail: " + ex.Message;
            return false;
        }
        finally
        {
            try
            {
                if (File.Exists(tempPath)) File.Delete(tempPath);
            }
            catch { }
        }
    }

    internal static void CollectLayoutIssues(Control parent, List<string> failures)
    {
        foreach (Control control in parent.Controls)
        {
            Label label = control as Label;
            if (label != null && label.Text.Length > 0 && !label.AutoSize)
            {
                int width = label.Width;
                if (width > 0)
                {
                    int needed = TextRenderer.MeasureText(label.Text, label.Font,
                        new Size(width, int.MaxValue), TextFormatFlags.WordBreak).Height;
                    if (label.Height + 1 < needed)
                    {
                        string sample = label.Text.Length > 40 ? label.Text.Substring(0, 40) : label.Text;
                        failures.Add("'" + sample + "' needs " + needed + "px, has " + label.Height + "px");
                    }
                }
            }
            CollectLayoutIssues(control, failures);
        }
    }

    internal static TabControl FindTabControl(Control parent)
    {
        foreach (Control control in parent.Controls)
        {
            TabControl tabs = control as TabControl;
            if (tabs != null) return tabs;
            TabControl nested = FindTabControl(control);
            if (nested != null) return nested;
        }
        return null;
    }

    internal static bool SelfTest()
    {
        List<string> failures = new List<string>();
        string selftestLog = Path.Combine(Path.GetTempPath(), "AOT3VRAMFix-GUI-selftest.log");
        try { if (File.Exists(selftestLog)) File.Delete(selftestLog); } catch { }
        byte[] crcInput = Encoding.ASCII.GetBytes("123456789");
        if (Crc32(crcInput) != 0xCBF43926u) failures.Add("CRC32 test vector mismatch");

        Dictionary<string, string> defaults = DefaultValues();
        if (defaults["PoolMode"] != "auto" || defaults["PoolLimitUnits"] != "128" ||
            defaults["WorkerThreadUnlock"] != "false" || defaults["UploadBoundsGuard"] != "true" ||
            defaults["GpuVramGB"] != "0")
            failures.Add("Default values mismatch");

        string validationError;
        if (!ValidateValues(defaults, out validationError)) failures.Add("Defaults failed validation: " + validationError);

        Dictionary<string, string> altered = DefaultValues();
        altered["PoolMode"] = "fixed";
        altered["PoolLimitUnits"] = "96";
        altered["LodDistanceScale"] = "1.5";
        altered["Telemetry"] = "false";
        byte[] block = BuildBlock(altered);
        if (block.Length != BlockBytes) failures.Add("Block size mismatch");
        byte[] file = new byte[BlockBytes + 123];
        Buffer.BlockCopy(block, 0, file, 123, BlockBytes);
        Dictionary<string, string> parsed;
        string err;
        if (!TryValidateBlock(file, out parsed, out err)) failures.Add("Roundtrip validate failed: " + err);
        else if (parsed["PoolMode"] != "fixed" || parsed["PoolLimitUnits"] != "96" ||
                 parsed["LodDistanceScale"] != "1.5" || parsed["Telemetry"] != "false")
            failures.Add("Roundtrip values mismatch");

        byte[] bad = (byte[])file.Clone();
        bad[123] = (byte)'X';
        if (TryValidateBlock(bad, out parsed, out err)) failures.Add("Bad magic accepted");
        bad = (byte[])file.Clone();
        bad[123 + 8] = 2;
        if (TryValidateBlock(bad, out parsed, out err)) failures.Add("Bad version accepted");
        bad = (byte[])file.Clone();
        WriteU32(bad, 123 + 12, (uint)MaxPayload + 1u);
        if (TryValidateBlock(bad, out parsed, out err)) failures.Add("Bad length accepted");
        bad = (byte[])file.Clone();
        bad[123 + 16] ^= 1;
        if (TryValidateBlock(bad, out parsed, out err)) failures.Add("Bad CRC accepted");
        bad = (byte[])file.Clone();
        bad[123 + 20] = 1;
        if (TryValidateBlock(bad, out parsed, out err)) failures.Add("Bad reserved field accepted");

        Dictionary<string, string> invalid = DefaultValues();
        invalid["PoolLimitUnits"] = "-1";
        if (ValidateValues(invalid, out validationError)) failures.Add("Negative PoolLimitUnits accepted");
        invalid = DefaultValues();
        invalid["LodDistanceScale"] = "3.0";
        if (ValidateValues(invalid, out validationError)) failures.Add("Out-of-range LodDistanceScale accepted");
        invalid = DefaultValues();
        invalid["LodDistanceScale"] = "1.5e0";
        if (ValidateValues(invalid, out validationError)) failures.Add("Exponent LodDistanceScale accepted");
        invalid = DefaultValues();
        invalid["LodDistanceScale"] = "1.50";
        if (!ValidateValues(invalid, out validationError)) failures.Add("Plain decimal LodDistanceScale rejected: " + validationError);
        invalid = DefaultValues();
        invalid["Mode"] = "bogus";
        if (ValidateValues(invalid, out validationError)) failures.Add("Invalid Mode accepted");
        invalid = DefaultValues();
        invalid["MaxStreamChunks"] = "-2";
        if (ValidateValues(invalid, out validationError)) failures.Add("Invalid MaxStreamChunks accepted");
        invalid = DefaultValues();
        invalid["Telemetry"] = "maybe";
        if (ValidateValues(invalid, out validationError)) failures.Add("Invalid bool accepted");
        invalid = DefaultValues();
        invalid["GpuVramGB"] = "-1";
        if (ValidateValues(invalid, out validationError)) failures.Add("Negative GpuVramGB accepted");
        invalid = DefaultValues();
        invalid["GpuVramGB"] = "513";
        if (ValidateValues(invalid, out validationError)) failures.Add("Oversized GpuVramGB accepted");
        invalid = DefaultValues();
        invalid["GpuVramGB"] = "8";
        if (!ValidateValues(invalid, out validationError)) failures.Add("Valid GpuVramGB rejected: " + validationError);
        invalid = DefaultValues();
        invalid["MinHeapMB"] = "8";
        if (ValidateValues(invalid, out validationError)) failures.Add("Too small MinHeapMB accepted");
        invalid = DefaultValues();
        invalid["MinHeapMB"] = "5000";
        invalid["MaxHeapMB"] = "4096";
        if (ValidateValues(invalid, out validationError)) failures.Add("MinHeapMB > MaxHeapMB accepted");
        invalid = DefaultValues();
        invalid["MaxHeapMB"] = "70000";
        if (ValidateValues(invalid, out validationError)) failures.Add("Oversized MaxHeapMB accepted");
        if (Array.IndexOf(VramGBChoices, 24u) < 0 || Array.IndexOf(VramGBChoices, 32u) < 0 ||
            Array.IndexOf(VramGBChoices, 11u) < 0 || Array.IndexOf(VramGBChoices, 96u) < 0)
            failures.Add("VRAM choices missing commercial capacities");
        if (Array.IndexOf(VramGBChoices, 7u) >= 0) failures.Add("Non-standard 7 GB VRAM choice present");
        invalid = DefaultValues();
        invalid["GpuVramGB"] = "7";
        if (ValidateValues(invalid, out validationError)) failures.Add("Non-choice GpuVramGB accepted");
        if (RecommendedPresetText(8u).IndexOf("128", StringComparison.Ordinal) < 0)
            failures.Add("8 GB recommendation missing 128");
        if (RecommendedPresetText(0u).IndexOf("Select", StringComparison.Ordinal) < 0)
            failures.Add("Empty VRAM recommendation missing prompt");

        string tempIni = Path.Combine(Path.GetTempPath(), "aot3cfg_selftest_" + Guid.NewGuid().ToString("N") + ".ini");
        try
        {
            File.WriteAllText(tempIni,
                "[Other]\nMode=log\n[General]\nMode=high_stream\nPoolLimitUnits=96\nUnknownKey=1\n");
            Dictionary<string, string> imported = DefaultValues();
            int count = ImportLegacyIni(tempIni, imported);
            if (count != 2 || imported["Mode"] != "high_stream" || imported["PoolLimitUnits"] != "96")
                failures.Add("Legacy INI import mismatch");
            Dictionary<string, string> lockedImport = DefaultValues();
            FileStream iniLock = new FileStream(tempIni, FileMode.Open, FileAccess.ReadWrite, FileShare.None);
            try
            {
                int lockedCount = ImportLegacyIni(tempIni, lockedImport);
                if (lockedCount != -1) failures.Add("Locked legacy INI did not report failure");
                if (lockedImport["PoolLimitUnits"] != "128") failures.Add("Locked legacy INI mutated values");
            }
            finally
            {
                iniLock.Dispose();
            }
            if (!IsDefaultConfiguration(DefaultValues())) failures.Add("Defaults not detected as default");
            if (IsDefaultConfiguration(altered)) failures.Add("Altered values detected as default");
        }
        finally
        {
            if (File.Exists(tempIni)) File.Delete(tempIni);
        }

        string tempDll = Path.Combine(Path.GetTempPath(), "aot3cfg_selftest_" + Guid.NewGuid().ToString("N") + ".dll");
        using (SetupForm form = new SetupForm("missing.dll", DefaultValues(), null, null))
        {
            form.CreateControl();
            form.PerformLayout();
            List<string> layoutIssues = new List<string>();
            CollectLayoutIssues(form, layoutIssues);
            if (layoutIssues.Count > 0) failures.Add("GUI label clipped: " + layoutIssues[0]);
            TabControl tabControl = FindTabControl(form);
            if (tabControl == null) failures.Add("GUI tabs missing");
            else
            {
                StringBuilder titles = new StringBuilder();
                for (int i = 0; i < tabControl.TabPages.Count; i++)
                {
                    if (i > 0) titles.Append("|");
                    titles.Append(tabControl.TabPages[i].Text);
                }
                if (titles.ToString() != "Pool VRAM|Residency Priority|Recommended Fixes|Experimental Fixes|Diagnostics and Logging")
                    failures.Add("GUI tab order mismatch: " + titles.ToString());
            }
            Control[] vramMatches = form.Controls.Find("GpuVramCombo", true);
            Control[] recMatches = form.Controls.Find("RecommendationLabel", true);
            Control[] limitMatches = form.Controls.Find("Field_PoolLimitUnits", true);
            if (vramMatches.Length != 1 || recMatches.Length != 1 || limitMatches.Length != 1)
                failures.Add("VRAM recommendation controls missing");
            else
            {
                ComboBox vramCombo = vramMatches[0] as ComboBox;
                Label recLabel = recMatches[0] as Label;
                TextBox limitBox = limitMatches[0] as TextBox;
                if (vramCombo == null || recLabel == null || limitBox == null)
                    failures.Add("VRAM recommendation control types wrong");
                else
                {
                    int idx8 = Array.IndexOf(VramGBChoices, 8u);
                    vramCombo.SelectedIndex = idx8;
                    if (recLabel.Text.IndexOf("128", StringComparison.Ordinal) < 0)
                        failures.Add("VRAM recommendation did not update for 8 GB");
                    if (limitBox.Text != "128") failures.Add("VRAM selection did not set PoolLimitUnits 128");
                    int idx12 = Array.IndexOf(VramGBChoices, 12u);
                    vramCombo.SelectedIndex = idx12;
                    if (limitBox.Text != "256") failures.Add("VRAM selection did not set PoolLimitUnits 256 for 12 GB");
                    int idx20 = Array.IndexOf(VramGBChoices, 20u);
                    vramCombo.SelectedIndex = idx20;
                    if (limitBox.Text != "384") failures.Add("VRAM selection did not set PoolLimitUnits 384 for 20 GB");
                    vramCombo.SelectedIndex = 0;
                    if (recLabel.Text.IndexOf("Select", StringComparison.Ordinal) < 0)
                        failures.Add("VRAM recommendation did not reset for Not set");
                }
            }
            using (RecommendedInfoForm info = new RecommendedInfoForm(8u))
            {
                info.CreateControl();
                info.PerformLayout();
                List<string> infoIssues = new List<string>();
                CollectLayoutIssues(info, infoIssues);
                if (infoIssues.Count > 0) failures.Add("Recommended info layout: " + infoIssues[0]);
                Control[] tableMatches = info.Controls.Find("VramTable", true);
                if (tableMatches.Length != 1) failures.Add("Recommended info table missing");
                else
                {
                    ListView table = tableMatches[0] as ListView;
                    if (table == null || table.Items.Count < 7) failures.Add("Recommended info table rows missing");
                    else if (table.Columns.Count != 3 || table.Columns[1].Text != "Recommended PoolLimitUnits")
                        failures.Add("Recommended info table columns mismatch");
                }
            }
        }
        try
        {
            byte[] initialBlock = BuildBlock(DefaultValues());
            byte[] original = new byte[BlockBytes + 100];
            Buffer.BlockCopy(initialBlock, 0, original, 100, BlockBytes);
            File.WriteAllBytes(tempDll, original);
            FileStream lockStream = new FileStream(tempDll, FileMode.Open, FileAccess.ReadWrite, FileShare.None);
            try
            {
                if (TryWriteDll(tempDll, DefaultValues(), out err)) failures.Add("Write to locked file succeeded");
            }
            finally
            {
                lockStream.Dispose();
            }
            byte[] after = File.ReadAllBytes(tempDll);
            bool unchanged = after.Length == original.Length;
            if (unchanged)
            {
                for (int i = 0; i < original.Length; i++)
                {
                    if (after[i] != original[i]) { unchanged = false; break; }
                }
            }
            if (!unchanged) failures.Add("Locked file was modified");

            if (!TryWriteDll(tempDll, altered, out err)) failures.Add("DLL write failed: " + err);
            else
            {
                Dictionary<string, string> readBack;
                if (!TryReadDll(tempDll, out readBack, out err)) failures.Add("DLL read failed: " + err);
                else if (readBack["PoolMode"] != "fixed" || readBack["PoolLimitUnits"] != "96" ||
                         readBack["LodDistanceScale"] != "1.5" || readBack["Telemetry"] != "false")
                    failures.Add("DLL write/read values mismatch");

                FileStream reader = new FileStream(tempDll, FileMode.Open, FileAccess.Read,
                    FileShare.ReadWrite | FileShare.Delete);
                try
                {
                    if (!TryWriteDll(tempDll, DefaultValues(), out err)) failures.Add("Atomic replace failed: " + err);
                }
                finally
                {
                    reader.Dispose();
                }
                if (TryReadDll(tempDll, out readBack, out err))
                {
                    if (readBack["PoolMode"] != "auto" || readBack["PoolLimitUnits"] != "128")
                        failures.Add("Atomic replace values mismatch");
                }
                else failures.Add("DLL read after atomic replace failed: " + err);
            }
        }
        finally
        {
            if (File.Exists(tempDll)) File.Delete(tempDll);
        }

        if (failures.Count > 0)
        {
            try
            {
                File.WriteAllLines(selftestLog, failures.ToArray());
            }
            catch { }
            return false;
        }
        return true;
    }
}

internal sealed class SetupForm : Form
{
    private readonly string _dllPath;
    private string _migratedIniPath;
    private readonly string _loadError;
    private Dictionary<string, string> _values;
    private Dictionary<string, CheckBox> _boolChecks = new Dictionary<string, CheckBox>();
    private Dictionary<string, TextBox> _textBoxes = new Dictionary<string, TextBox>();
    private ComboBox _vramCombo;
    private ComboBox _modeCombo;
    private ComboBox _priorityCombo;
    private bool _loadingControls;
    private NumericUpDown _minHeapBox;
    private NumericUpDown _maxHeapBox;
    private NumericUpDown _lodBox;
    private RadioButton _poolAuto;
    private RadioButton _poolFixed;
    private RadioButton _poolStock;
    private Label _recommendationLabel;
    private Button _saveButton;
    private Button _reloadButton;

    internal SetupForm(string dllPath, Dictionary<string, string> values, string migratedIniPath, string loadError)
    {
        _dllPath = dllPath;
        _values = values ?? ConfigBlock.DefaultValues();
        _migratedIniPath = migratedIniPath;
        _loadError = loadError;

        Text = "AOT3 VRAM Pool Fix - Setup";
        ClientSize = new Size(820, 700);
        StartPosition = FormStartPosition.CenterScreen;
        AutoScaleMode = AutoScaleMode.Font;
        MinimumSize = new Size(820, 500);

        TableLayoutPanel root = new TableLayoutPanel();
        root.Dock = DockStyle.Fill;
        root.ColumnCount = 1;
        root.RowCount = 2;
        root.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100F));
        root.RowStyles.Add(new RowStyle(SizeType.Percent, 100F));
        root.RowStyles.Add(new RowStyle(SizeType.Absolute, 48F));
        Controls.Add(root);

        FlowLayoutPanel buttonPanel = new FlowLayoutPanel();
        buttonPanel.Dock = DockStyle.Fill;
        buttonPanel.FlowDirection = FlowDirection.RightToLeft;
        buttonPanel.Padding = new Padding(8);
        root.Controls.Add(buttonPanel, 0, 1);

        _saveButton = new Button();
        _saveButton.Text = "Save";
        _saveButton.Width = 110;
        _saveButton.Click += delegate { SaveConfiguration(); };
        buttonPanel.Controls.Add(_saveButton);

        _reloadButton = new Button();
        _reloadButton.Text = "Reload";
        _reloadButton.Width = 110;
        _reloadButton.Click += delegate { ReloadConfiguration(); };
        buttonPanel.Controls.Add(_reloadButton);

        Button defaultsButton = new Button();
        defaultsButton.Text = "Restore defaults";
        defaultsButton.Width = 130;
        defaultsButton.Click += delegate { LoadControls(ConfigBlock.DefaultValues()); };
        buttonPanel.Controls.Add(defaultsButton);

        TabControl tabs = new TabControl();
        tabs.Dock = DockStyle.Fill;
        root.Controls.Add(tabs, 0, 0);

        BuildPoolTab(tabs);
        BuildResidencyTab(tabs);
        BuildRecommendedTab(tabs);
        BuildExperimentalTab(tabs);
        BuildDiagnosticsTab(tabs);

        LoadControls(_values);
        if (_loadError != null)
        {
            _saveButton.Enabled = false;
            _reloadButton.Enabled = false;
            Shown += delegate
            {
                MessageBox.Show(this, "Cannot use embedded configuration: " + _loadError,
                    "AOT3 VRAM Pool Fix", MessageBoxButtons.OK, MessageBoxIcon.Error);
            };
        }
    }

    private FlowLayoutPanel AddTab(TabControl tabs, string title)
    {
        TabPage page = new TabPage(title);
        FlowLayoutPanel content = new FlowLayoutPanel();
        content.Dock = DockStyle.Fill;
        content.AutoScroll = true;
        content.FlowDirection = FlowDirection.TopDown;
        content.WrapContents = false;
        content.Padding = new Padding(8);
        page.Controls.Add(content);
        tabs.TabPages.Add(page);
        return content;
    }

    private GroupBox MakeGroup(FlowLayoutPanel parent, string title)
    {
        GroupBox g = new GroupBox();
        g.Text = title;
        g.Width = 748;
        g.Height = 20;
        g.Margin = new Padding(4, 4, 4, 10);
        parent.Controls.Add(g);
        return g;
    }

    private Label AddLabel(GroupBox parent, string text, int x, int y, int width, Color? color)
    {
        Label lbl = new Label();
        lbl.AutoSize = true;
        lbl.MaximumSize = new Size(width, 0);
        lbl.Text = text;
        lbl.Location = new Point(x, y);
        if (color.HasValue) lbl.ForeColor = color.Value;
        parent.Controls.Add(lbl);
        return lbl;
    }

    private void AddCheckRow(GroupBox g, string key, string title, string description, ref int y, bool warning)
    {
        CheckBox cb = new CheckBox();
        cb.Text = title;
        cb.AutoSize = true;
        cb.Location = new Point(16, y);
        g.Controls.Add(cb);
        if (key != null) _boolChecks[key] = cb;
        Color c = warning ? Color.DarkRed : Color.DimGray;
        Label desc = AddLabel(g, description, 34, y + 21, 692, c);
        y += 21 + desc.Height + 8;
    }

    private void AddRadioRow(GroupBox g, RadioButton rb, string title, string description, ref int y)
    {
        rb.Text = title;
        rb.AutoSize = true;
        rb.Location = new Point(16, y);
        g.Controls.Add(rb);
        Label desc = AddLabel(g, description, 34, y + 21, 692, Color.DimGray);
        y += 21 + desc.Height + 8;
    }

    private void AddTextRow(GroupBox g, string key, string label, ref int y)
    {
        Label lbl = AddLabel(g, label, 16, y + 3, 220, Color.Black);
        TextBox tb = new TextBox();
        tb.Name = "Field_" + key;
        tb.Location = new Point(245, y);
        tb.Width = 160;
        g.Controls.Add(tb);
        _textBoxes[key] = tb;
        y += Math.Max(28, lbl.Height + 8);
    }

    private ComboBox AddComboRow(GroupBox g, string label, string[] items, string description, ref int y)
    {
        Label lbl = AddLabel(g, label, 16, y + 3, 220, Color.Black);
        ComboBox cb = new ComboBox();
        cb.DropDownStyle = ComboBoxStyle.DropDownList;
        cb.Location = new Point(245, y);
        cb.Width = 180;
        cb.Items.AddRange(items);
        g.Controls.Add(cb);
        y += Math.Max(28, lbl.Height + 8);
        if (!string.IsNullOrEmpty(description))
        {
            Label desc = AddLabel(g, description, 245, y, 470, Color.DimGray);
            y += desc.Height + 8;
        }
        return cb;
    }

    private NumericUpDown AddNumericRow(GroupBox g, string label, decimal min, decimal max, decimal increment, int decimals, ref int y)
    {
        Label lbl = AddLabel(g, label, 16, y + 3, 220, Color.Black);
        NumericUpDown box = new NumericUpDown();
        box.Location = new Point(245, y);
        box.Width = 120;
        box.DecimalPlaces = decimals;
        box.Minimum = min;
        box.Maximum = max;
        box.Increment = increment;
        box.ThousandsSeparator = false;
        g.Controls.Add(box);
        y += Math.Max(28, lbl.Height + 8);
        return box;
    }

    private void BuildPoolTab(TabControl tabs)
    {
        FlowLayoutPanel content = AddTab(tabs, "Pool VRAM");
        GroupBox g = MakeGroup(content, "Pool VRAM");
        int y = 24;

        AddLabel(g, "GPU VRAM", 16, y + 3, 220, Color.Black);
        _vramCombo = new ComboBox();
        _vramCombo.Name = "GpuVramCombo";
        _vramCombo.DropDownStyle = ComboBoxStyle.DropDownList;
        _vramCombo.Location = new Point(245, y);
        _vramCombo.Width = 270;
        for (int i = 0; i < ConfigBlock.VramGBChoices.Length; i++)
            _vramCombo.Items.Add(ConfigBlock.VramChoiceLabel(ConfigBlock.VramGBChoices[i]));
        g.Controls.Add(_vramCombo);
        Label vramHelp = AddLabel(g,
            "Choose your GPU's VRAM. Selecting a value fills the recommended PoolMode and PoolLimitUnits below. Auto still reads the real GPU budget at runtime; this choice only drives the recommendation.",
            16, y + 28, 708, Color.DimGray);
        y += 28 + vramHelp.Height + 8;

        GroupBox rec = new GroupBox();
        rec.Text = "Recommended for this GPU";
        rec.Location = new Point(16, y);
        rec.Size = new Size(716, 104);
        _recommendationLabel = new Label();
        _recommendationLabel.Name = "RecommendationLabel";
        _recommendationLabel.AutoSize = true;
        _recommendationLabel.MaximumSize = new Size(475, 0);
        _recommendationLabel.Location = new Point(12, 24);
        rec.Controls.Add(_recommendationLabel);
        Button infoButton = new Button();
        infoButton.Text = "Recommended settings info...";
        infoButton.Location = new Point(505, 22);
        infoButton.Size = new Size(195, 28);
        infoButton.Click += delegate { ShowRecommendedInfo(); };
        rec.Controls.Add(infoButton);
        g.Controls.Add(rec);
        y += rec.Height + 10;

        _vramCombo.SelectedIndexChanged += delegate { OnVramSelectionChanged(); };

        _poolAuto = new RadioButton();
        _poolAuto.Name = "PoolModeAuto";
        AddRadioRow(g, _poolAuto, "Auto (recommended)",
            "Recommended. Reads the active GPU's local memory budget at runtime and only lowers the pool on the tested 6-10 GB band. Keeps the stock pool on other GPUs or if the query fails; never raises it.", ref y);
        _poolFixed = new RadioButton();
        _poolFixed.Name = "PoolModeFixed";
        AddRadioRow(g, _poolFixed, "Fixed",
            "Manual downward-only limits. Lower values free more VRAM but can cause pop-in or loading hangs; use Auto unless you need a specific cap.", ref y);
        _poolStock = new RadioButton();
        _poolStock.Name = "PoolModeStock";
        AddRadioRow(g, _poolStock, "Stock",
            "Leaves the engine streaming pool at its stock size (no cap).", ref y);
        AddTextRow(g, "PoolInitialUnits", "PoolInitialUnits (0 = stock)", ref y);
        AddTextRow(g, "PoolChunkUnits", "PoolChunkUnits (0 = stock)", ref y);
        AddTextRow(g, "PoolLimitUnits", "PoolLimitUnits (0 = stock)", ref y);
        Label poolHelp = AddLabel(g,
            "Pool units: 1 unit is about 15.7 MiB. Leave 0 to keep engine stock values (usually 48 initial, 16 per expansion chunk). PoolLimitUnits 128 is recommended on 8 GB cards; 144 adds headroom; 96 frees more VRAM but has caused loading hangs.",
            16, y, 708, Color.DimGray);
        y += poolHelp.Height + 8;
        _poolAuto.CheckedChanged += delegate { UpdatePoolFields(); };
        _poolFixed.CheckedChanged += delegate { UpdatePoolFields(); };
        _poolStock.CheckedChanged += delegate { UpdatePoolFields(); };
        g.Height = y + 8;
    }

    private void BuildResidencyTab(TabControl tabs)
    {
        FlowLayoutPanel content = AddTab(tabs, "Residency Priority");
        GroupBox g = MakeGroup(content, "Residency Priority");
        int y = 24;
        AddCheckRow(g, "Enabled", "Enabled",
            "Master switch for D3D12 heap residency priority. When off, Mode, Priority and heap limits below are ignored.",
            ref y, false);
        _modeCombo = AddComboRow(g, "Mode", ConfigBlock.Modes,
            "Which heaps get priority:\r\n- high_large (recommended): DEFAULT heaps sized MinHeapMB-MaxHeapMB\r\n- high_stream: heaps near the first streaming heap size\r\n- high_default: all DEFAULT heaps\r\n- high_all: every heap\r\n- log: logging only, no priority changes",
            ref y);
        _priorityCombo = AddComboRow(g, "Priority", ConfigBlock.Priorities,
            "Priority applied to matching heaps:\r\n- high (recommended): keep resident ahead of normal memory\r\n- maximum: more aggressive, may compete with other apps\r\n- normal: no preference\r\n- low / minimum: de-prioritize (mostly for testing)",
            ref y);
        _minHeapBox = AddNumericRow(g, "MinHeapMB (16-65536)", 16m, 65536m, 16m, 0, ref y);
        Label minHelp = AddLabel(g,
            "Minimum heap size in MiB to prioritize. Default 192; typical range 64-1024. Must be less than or equal to MaxHeapMB.",
            16, y, 708, Color.DimGray);
        y += minHelp.Height + 8;
        _maxHeapBox = AddNumericRow(g, "MaxHeapMB (16-65536)", 16m, 65536m, 256m, 0, ref y);
        Label maxHelp = AddLabel(g,
            "Maximum heap size in MiB to prioritize. Default 4096; typical range 1024-8192. Must be at least MinHeapMB.",
            16, y, 708, Color.DimGray);
        y += maxHelp.Height + 8;
        _lodBox = AddNumericRow(g, "LodDistanceScale (0.5-2.0)", 0.5m, 2.0m, 0.05m, 2, ref y);
        Label lodHelp = AddLabel(g,
            "Experimental LOD distance multiplier: 1.00 = off (engine default). Above 1.0 keeps higher-detail models farther away; below 1.0 brings detail closer. Requires restart; may cost CPU/VRAM; keep 1.00 unless testing.",
            16, y, 708, Color.DimGray);
        y += lodHelp.Height + 8;
        AddCheckRow(g, "ForcePriority", "ForcePriority",
            "Overrides priority requests made directly by the game. Only for testing; can have unexpected effects. Leave off.",
            ref y, false);
        g.Height = y + 8;
    }

    private void BuildRecommendedTab(TabControl tabs)
    {
        FlowLayoutPanel content = AddTab(tabs, "Recommended Fixes");
        GroupBox g = MakeGroup(content, "Recommended Fixes");
        int y = 24;
        AddCheckRow(g, "UploadBoundsGuard", "UploadBoundsGuard",
            "Adds a safety check to graphics upload copies: oversized copies are skipped instead of risking a crash. Recommended.",
            ref y, false);
        AddCheckRow(g, "StreamingFenceYield", "StreamingFenceYield",
            "When the loader is stuck waiting on the same GPU upload fence, pauses briefly (1 ms) instead of busy-spinning. Helps reduce stutter and CPU contention.",
            ref y, false);
        AddCheckRow(g, "LoaderPriorityBoost", "LoaderPriorityBoost",
            "Temporarily raises the priority of loading threads during load bursts and requests a finer system timer only when needed; restores both when loading finishes.",
            ref y, false);
        g.Height = y + 8;
    }

    private void BuildExperimentalTab(TabControl tabs)
    {
        FlowLayoutPanel content = AddTab(tabs, "Experimental Fixes");
        GroupBox g = MakeGroup(content, "Experimental Fixes (keep disabled unless testing)");
        int y = 24;
        AddCheckRow(g, "WorkerThreadUnlock", "WorkerThreadUnlock (performance experiment, unstable)",
            "Could speed up loading by allowing more worker threads for models, textures and effects. Can raise CPU load; on one test system it caused broken visuals and lower performance. Keep off unless testing.",
            ref y, true);
        AddCheckRow(g, "ElideEmptyCopySignals", "ElideEmptyCopySignals (minor performance experiment)",
            "Skips a few redundant GPU copy-queue signal calls when no GPU work is pending. Only a small CPU-side saving; keep off unless testing.",
            ref y, true);
        AddCheckRow(g, "UploadBatchSubmit", "UploadBatchSubmit (performance experiment, unproven safety)",
            "Reduces CPU submission overhead by batching several small GPU upload commands into one. May give a small loading gain, but the graphics API may overlap batched commands; keep off unless testing.",
            ref y, true);
        AddCheckRow(g, "VideoReleaseGuard", "VideoReleaseGuard (crash workaround, no speed gain)",
            "Tries to prevent a rare crash when the game closes a video stream. It is a safety workaround for Media Foundation, not a performance option, and may keep video objects alive. Keep off unless testing.",
            ref y, true);
        g.Height = y + 8;
    }

    private void BuildDiagnosticsTab(TabControl tabs)
    {
        FlowLayoutPanel content = AddTab(tabs, "Diagnostics and Logging");
        GroupBox g = MakeGroup(content, "Diagnostics and Logging");
        int y = 24;
        AddCheckRow(g, "Telemetry", "Telemetry",
            "Writes a short Telemetry 5s summary to AOT3VRAMFix.log every 5 seconds with counters and fence wait times; useful for diagnosing stutter.",
            ref y, false);
        AddCheckRow(g, "StreamTrace", "StreamTrace",
            "Writes a bounded diagnostic trace (up to 16,384 records) of streaming heaps and placed resources. For troubleshooting only; it can grow the log.",
            ref y, false);
        AddCheckRow(g, "LogSetPriority", "LogSetPriority",
            "Logs MakeResident, Evict and SetResidencyPriority calls.",
            ref y, false);
        AddCheckRow(g, "LogCreate", "LogCreate",
            "Logs CreateHeap calls, including backtraces.",
            ref y, false);
        AddCheckRow(g, "LogResources", "LogResources",
            "Verbose logging of committed and placed resources; produces a large log.",
            ref y, false);
        AddCheckRow(g, "LogFlush", "LogFlush",
            "Flushes the log file after every line (safer after a crash, slightly slower).",
            ref y, false);
        AddTextRow(g, "MaxStreamChunks", "MaxStreamChunks (-1 = unlimited)", ref y);
        Label warning = AddLabel(g,
            "Leave MaxStreamChunks at -1. Blocking or limiting streaming expansion heaps can crash or hang loading.",
            16, y, 708, Color.DarkRed);
        y += warning.Height + 8;
        g.Height = y + 8;
    }

    private void UpdatePoolFields()
    {
        bool fixedMode = _poolFixed.Checked;
        string[] keys = new string[] { "PoolInitialUnits", "PoolChunkUnits", "PoolLimitUnits" };
        for (int i = 0; i < keys.Length; i++)
        {
            if (_textBoxes.ContainsKey(keys[i])) _textBoxes[keys[i]].Enabled = fixedMode;
        }
    }

    private uint SelectedVramGB()
    {
        int idx = _vramCombo == null ? -1 : _vramCombo.SelectedIndex;
        if (idx < 0 || idx >= ConfigBlock.VramGBChoices.Length) return 0u;
        return ConfigBlock.VramGBChoices[idx];
    }

    private void UpdateRecommendation()
    {
        if (_recommendationLabel == null) return;
        _recommendationLabel.Text = ConfigBlock.RecommendedPresetText(SelectedVramGB());
    }

    private void OnVramSelectionChanged()
    {
        UpdateRecommendation();
        if (_loadingControls) return;
        uint vram = SelectedVramGB();
        if (vram == 0u) return;
        ConfigBlock.VramRecommendation rec = ConfigBlock.GetVramRecommendation(vram);
        if (rec == null) return;
        _poolAuto.Checked = true;
        _poolFixed.Checked = false;
        _poolStock.Checked = false;
        _textBoxes["PoolInitialUnits"].Text = "0";
        _textBoxes["PoolChunkUnits"].Text = "0";
        _textBoxes["PoolLimitUnits"].Text = rec.PoolLimitUnits.ToString(CultureInfo.InvariantCulture);
        UpdatePoolFields();
    }

    private void ShowRecommendedInfo()
    {
        using (RecommendedInfoForm info = new RecommendedInfoForm(SelectedVramGB()))
        {
            info.ShowDialog(this);
        }
    }

    private string ValueOrDefault(Dictionary<string, string> values, string key)
    {
        if (values != null && values.ContainsKey(key) && values[key] != null) return values[key];
        Dictionary<string, string> defaults = ConfigBlock.DefaultValues();
        return defaults[key];
    }

    private void SetNumericSafe(NumericUpDown box, string raw, decimal fallback)
    {
        decimal parsed;
        if (!decimal.TryParse(raw.Trim(), NumberStyles.AllowLeadingSign | NumberStyles.AllowDecimalPoint,
            CultureInfo.InvariantCulture, out parsed))
            parsed = fallback;
        if (parsed < box.Minimum) parsed = box.Minimum;
        if (parsed > box.Maximum) parsed = box.Maximum;
        box.Value = parsed;
    }

    private void LoadControls(Dictionary<string, string> values)
    {
        _loadingControls = true;
        try
        {
        _values = values ?? ConfigBlock.DefaultValues();
        foreach (KeyValuePair<string, CheckBox> kv in _boolChecks)
        {
            bool parsed;
            string raw = ValueOrDefault(_values, kv.Key);
            if (!ConfigBlock.TryParseBool(raw, out parsed))
            {
                ConfigBlock.TryParseBool(ConfigBlock.DefaultValues()[kv.Key], out parsed);
            }
            kv.Value.Checked = parsed;
        }
        _modeCombo.SelectedItem = FindComboItem(_modeCombo, ValueOrDefault(_values, "Mode"));
        if (_modeCombo.SelectedIndex < 0) _modeCombo.SelectedIndex = 0;
        _priorityCombo.SelectedItem = FindComboItem(_priorityCombo, ValueOrDefault(_values, "Priority"));
        if (_priorityCombo.SelectedIndex < 0) _priorityCombo.SelectedIndex = 0;
        string poolMode = ValueOrDefault(_values, "PoolMode").Trim().ToLowerInvariant();
        _poolAuto.Checked = poolMode == "auto";
        _poolFixed.Checked = poolMode == "fixed";
        _poolStock.Checked = poolMode == "stock";
        if (!_poolAuto.Checked && !_poolFixed.Checked && !_poolStock.Checked) _poolAuto.Checked = true;
        uint savedVram;
        if (!uint.TryParse(ValueOrDefault(_values, "GpuVramGB").Trim(), NumberStyles.None,
            CultureInfo.InvariantCulture, out savedVram))
            savedVram = 0u;
        int vramIndex = Array.IndexOf(ConfigBlock.VramGBChoices, savedVram);
        _vramCombo.SelectedIndex = vramIndex >= 0 ? vramIndex : 0;
        foreach (KeyValuePair<string, TextBox> kv in _textBoxes)
        {
            kv.Value.Text = ValueOrDefault(_values, kv.Key);
        }
        SetNumericSafe(_minHeapBox, ValueOrDefault(_values, "MinHeapMB"), 192m);
        SetNumericSafe(_maxHeapBox, ValueOrDefault(_values, "MaxHeapMB"), 4096m);
        SetNumericSafe(_lodBox, ValueOrDefault(_values, "LodDistanceScale"), 1.0m);
        UpdatePoolFields();
        UpdateRecommendation();
        }
        finally
        {
            _loadingControls = false;
        }
    }

    private object FindComboItem(ComboBox combo, string value)
    {
        for (int i = 0; i < combo.Items.Count; i++)
        {
            string item = combo.Items[i].ToString();
            if (string.Equals(item, value.Trim(), StringComparison.OrdinalIgnoreCase)) return item;
        }
        return null;
    }

    private bool CollectControls(out Dictionary<string, string> values, out string error)
    {
        values = ConfigBlock.DefaultValues();
        foreach (KeyValuePair<string, CheckBox> kv in _boolChecks)
        {
            values[kv.Key] = kv.Value.Checked ? "true" : "false";
        }
        values["Mode"] = _modeCombo.SelectedItem == null ? "high_large" : _modeCombo.SelectedItem.ToString();
        values["Priority"] = _priorityCombo.SelectedItem == null ? "high" : _priorityCombo.SelectedItem.ToString();
        values["PoolMode"] = _poolStock.Checked ? "stock" : (_poolFixed.Checked ? "fixed" : "auto");
        foreach (KeyValuePair<string, TextBox> kv in _textBoxes)
        {
            values[kv.Key] = kv.Value.Text.Trim();
        }
        values["GpuVramGB"] = SelectedVramGB().ToString(CultureInfo.InvariantCulture);
        values["MinHeapMB"] = ((uint)_minHeapBox.Value).ToString(CultureInfo.InvariantCulture);
        values["MaxHeapMB"] = ((uint)_maxHeapBox.Value).ToString(CultureInfo.InvariantCulture);
        values["LodDistanceScale"] = _lodBox.Value.ToString("0.##", CultureInfo.InvariantCulture);
        if (!ConfigBlock.ValidateValues(values, out error)) return false;
        double lod;
        if (double.TryParse(values["LodDistanceScale"],
            NumberStyles.AllowLeadingSign | NumberStyles.AllowDecimalPoint, CultureInfo.InvariantCulture, out lod))
        {
            values["LodDistanceScale"] = lod.ToString("0.####", CultureInfo.InvariantCulture);
        }
        return true;
    }

    private void SaveConfiguration()
    {
        Dictionary<string, string> values;
        string error;
        if (!CollectControls(out values, out error))
        {
            MessageBox.Show(this, "Invalid configuration:\n" + error, "AOT3 VRAM Pool Fix",
                MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return;
        }
        if (Process.GetProcessesByName("AOT3").Length > 0)
        {
            MessageBox.Show(this, "Close AOT3.exe before saving the configuration.", "AOT3 VRAM Pool Fix",
                MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return;
        }
        if (!ConfigBlock.TryWriteDll(_dllPath, values, out error))
        {
            MessageBox.Show(this, "Cannot save configuration to XINPUT1_4.dll:\n" + error, "AOT3 VRAM Pool Fix",
                MessageBoxButtons.OK, MessageBoxIcon.Error);
            return;
        }
        _values = values;
        if (_migratedIniPath != null)
        {
            string ini = _migratedIniPath;
            _migratedIniPath = null;
            try { if (File.Exists(ini)) File.Delete(ini); } catch { }
        }
        MessageBox.Show(this, "Configuration saved to XINPUT1_4.dll. Launch AOT3.exe normally.", "AOT3 VRAM Pool Fix",
            MessageBoxButtons.OK, MessageBoxIcon.Information);
    }

    private void ReloadConfiguration()
    {
        Dictionary<string, string> values;
        string error;
        if (!ConfigBlock.TryReadDll(_dllPath, out values, out error))
        {
            MessageBox.Show(this, "Cannot read configuration from XINPUT1_4.dll:\n" + error, "AOT3 VRAM Pool Fix",
                MessageBoxButtons.OK, MessageBoxIcon.Error);
            return;
        }
        LoadControls(values);
    }
}

internal sealed class RecommendedInfoForm : Form
{
    internal RecommendedInfoForm(uint selectedVramGB)
    {
        Text = "Recommended PoolLimitUnits by GPU VRAM";
        ClientSize = new Size(760, 380);
        MinimumSize = new Size(760, 360);
        StartPosition = FormStartPosition.CenterParent;
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        MinimizeBox = false;
        ShowInTaskbar = false;
        AutoScaleMode = AutoScaleMode.Font;

        TableLayoutPanel root = new TableLayoutPanel();
        root.Dock = DockStyle.Fill;
        root.ColumnCount = 1;
        root.RowCount = 3;
        root.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100F));
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        root.RowStyles.Add(new RowStyle(SizeType.Percent, 100F));
        root.RowStyles.Add(new RowStyle(SizeType.Absolute, 48F));
        root.Padding = new Padding(10);
        Controls.Add(root);

        Label subtitle = new Label();
        subtitle.AutoSize = true;
        subtitle.MaximumSize = new Size(720, 0);
        subtitle.Text = "Recommended PoolLimitUnits for each GPU VRAM tier. Selecting a VRAM in Setup fills PoolMode=Auto and PoolLimitUnits with the limit below. Auto mode still reads the real GPU budget at runtime; if you switch to Fixed, this value becomes the manual cap.";
        subtitle.ForeColor = Color.DimGray;
        subtitle.Margin = new Padding(4, 0, 4, 8);
        root.Controls.Add(subtitle, 0, 0);

        ListView table = new ListView();
        table.Name = "VramTable";
        table.View = View.Details;
        table.FullRowSelect = true;
        table.GridLines = true;
        table.HideSelection = false;
        table.MultiSelect = false;
        table.HeaderStyle = ColumnHeaderStyle.Nonclickable;
        table.Dock = DockStyle.Fill;
        table.Margin = new Padding(4, 0, 4, 0);
        table.Columns.Add("GPU VRAM", 150);
        table.Columns.Add("Recommended PoolLimitUnits", 230);
        table.Columns.Add("Notes", 330);
        ConfigBlock.VramRecommendation selectedRec = ConfigBlock.GetVramRecommendation(selectedVramGB);
        int selectedIndex = 0;
        List<ConfigBlock.VramRecommendation> rows = ConfigBlock.VramInfoRows();
        for (int i = 0; i < rows.Count; i++)
        {
            ConfigBlock.VramRecommendation rec = rows[i];
            ListViewItem item = new ListViewItem(rec.TierLabel);
            item.SubItems.Add(rec.PoolLimitUnits.ToString(CultureInfo.InvariantCulture));
            item.SubItems.Add(rec.TableNotes);
            table.Items.Add(item);
            if (selectedRec != null && selectedRec.TierLabel == rec.TierLabel) selectedIndex = i;
        }
        root.Controls.Add(table, 0, 1);
        if (table.Items.Count > 0)
        {
            table.Items[selectedIndex].Selected = true;
            table.Items[selectedIndex].EnsureVisible();
        }

        FlowLayoutPanel buttonPanel = new FlowLayoutPanel();
        buttonPanel.Dock = DockStyle.Fill;
        buttonPanel.FlowDirection = FlowDirection.RightToLeft;
        buttonPanel.Padding = new Padding(4, 8, 4, 4);
        Button ok = new Button();
        ok.Text = "OK";
        ok.Width = 100;
        ok.DialogResult = DialogResult.OK;
        buttonPanel.Controls.Add(ok);
        root.Controls.Add(buttonPanel, 0, 2);
        AcceptButton = ok;
        CancelButton = ok;
    }
}

internal static class Program
{
    [STAThread]
    internal static int Main(string[] args)
    {
        if (args != null && args.Length >= 1 && args[0] == "--selftest")
        {
            return ConfigBlock.SelfTest() ? 0 : 1;
        }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);

        string baseDir = AppDomain.CurrentDomain.BaseDirectory;
        string dllPath = Path.Combine(baseDir, "XINPUT1_4.dll");
        Dictionary<string, string> values = ConfigBlock.DefaultValues();
        string loadError = null;
        if (!File.Exists(dllPath))
        {
            loadError = "XINPUT1_4.dll not found next to the setup executable.";
        }
        else
        {
            string readError;
            if (!ConfigBlock.TryReadDll(dllPath, out values, out readError)) loadError = readError;
        }

        string migratedIni = null;
        if (loadError == null)
        {
            string iniPath = Path.Combine(baseDir, "AOT3VRAMFix.ini");
            if (File.Exists(iniPath) && ConfigBlock.IsDefaultConfiguration(values))
            {
                DialogResult result = MessageBox.Show(
                    "Legacy AOT3VRAMFix.ini found. Import its settings?\nThe INI will be removed after a successful save.",
                    "AOT3 VRAM Pool Fix", MessageBoxButtons.YesNo, MessageBoxIcon.Question);
                if (result == DialogResult.Yes)
                {
                    int imported = ConfigBlock.ImportLegacyIni(iniPath, values);
                    if (imported < 0)
                    {
                        MessageBox.Show("Could not read the legacy AOT3VRAMFix.ini. The INI was kept.",
                            "AOT3 VRAM Pool Fix", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                    }
                    else
                    {
                        migratedIni = iniPath;
                    }
                }
            }
        }

        SetupForm form = new SetupForm(dllPath, values, migratedIni, loadError);
        Application.Run(form);
        return 0;
    }
}
