// UI parity kit (tools/ui_parity): drives a Sim-QVFR launcher through its UI Automation tree (src/launcher/ui/
// accessibility.cpp) to record what every page shows and does, so a visual change can be shown to keep every function.
// Loaded by ui_parity.ps1 with Add-Type (Windows PowerShell 5.1: C# 5, no newer syntax).
//   Session   one launcher process: start, size the window, read the tree, act on a control, keys, wheel, capture.
//   Explorer  walks every game x tab x page, its Mores and card menus, the profile menu and the panels, calling a visitor.
//   Capture   the visitor that writes dumps, Tab orders and screenshots.
//   Replay    acts on every setting control and records the ini files' hashes and the tree's changes.
//   Compare   two run folders: dumps, Tab orders and replay must match; screenshots side by side.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows.Automation;

namespace UiParity {

public static class Native {
    [DllImport("user32.dll")] public static extern bool PostMessageW(IntPtr h, uint m, IntPtr w, IntPtr l);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool AdjustWindowRectExForDpi(ref RECT r, uint style, bool menu, uint exStyle, uint dpi);
    [DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr ctx);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
    public delegate bool EnumProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc f, IntPtr l);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] public static extern bool RedrawWindow(IntPtr h, IntPtr rect, IntPtr rgn, uint flags);
    [DllImport("user32.dll")] public static extern IntPtr SendMessageTimeoutW(IntPtr h, uint m, IntPtr w, IntPtr l, uint flags, uint ms, out IntPtr result);
    // Starting the launcher without the keyboard focus (CreateProcess with SW_SHOWNOACTIVATE), and its children (Toolhelp).
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct STARTUPINFO {
        public int cb; public string reserved, desktop, title; public int x, y, w, h, xChars, yChars, fill, flags;
        public short show, reserved2; public IntPtr reserved3, stdIn, stdOut, stdErr;
    }
    [StructLayout(LayoutKind.Sequential)] public struct PROCESS_INFORMATION { public IntPtr process, thread; public int pid, tid; }
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool CreateProcessW(string app, StringBuilder cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags, string env,
                                             string dir, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct PROCESSENTRY32 {
        public int size, usage, pid; public IntPtr heap; public int module, threads, parent, priority, flags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string exe;
    }
    [DllImport("kernel32.dll")] public static extern IntPtr CreateToolhelp32Snapshot(uint flags, int pid);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] public static extern bool Process32FirstW(IntPtr s, ref PROCESSENTRY32 e);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] public static extern bool Process32NextW(IntPtr s, ref PROCESSENTRY32 e);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern IntPtr VirtualAllocEx(IntPtr proc, IntPtr at, UIntPtr size, uint type, uint protect);
    [DllImport("kernel32.dll")] public static extern bool VirtualFreeEx(IntPtr proc, IntPtr at, UIntPtr size, uint type);
    [DllImport("kernel32.dll")] public static extern bool WriteProcessMemory(IntPtr proc, IntPtr at, byte[] data, UIntPtr size, out UIntPtr written);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    public const uint SWP_NOZORDER = 0x4, SWP_NOACTIVATE = 0x10, SWP_NOSENDCHANGING = 0x400;
    public const uint WS_OVERLAPPEDWINDOW = 0x00CF0000;
    public const uint WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_MOUSEWHEEL = 0x20A, WM_MOUSELEAVE = 0x2A3, WM_DPICHANGED = 0x2E0;
    public static readonly IntPtr PerMonitorV2 = new IntPtr(-4);
    public static void Dpi() { SetThreadDpiAwarenessContext(PerMonitorV2); }
}

// One element of the tree as read.
public class El {
    public string Id = "";
    public int Ctl = int.MinValue, Opt = -1;
    public string Enum = "", Type = "", Name = "", Help = "", Toggle = "", Range = "", Value = "";
    public int Selected = -1;  // -1: no SelectionItem pattern
    public bool Offscreen, Focus;
    public Rectangle Rect;
    // The element by its Ctl enum's name and option (kLaunch_-1), not the enum's number: a new Ctl value inserted by a
    // later change renumbers the AutomationIds after it without changing any function.
    public string Key { get { return Enum.Length > 0 ? Enum + "_" + Opt : Id; } }
    // The functional line: what a later visual change must keep (no geometry).
    public string Line() {
        var b = new StringBuilder("{");
        b.Append("\"key\":").Append(Json.Str(Key));
        b.Append(",\"type\":").Append(Json.Str(Type));
        b.Append(",\"name\":").Append(Json.Str(Name));
        if (Help.Length > 0) b.Append(",\"help\":").Append(Json.Str(Help));
        if (Toggle.Length > 0) b.Append(",\"toggle\":").Append(Json.Str(Toggle));
        if (Range.Length > 0) b.Append(",\"range\":").Append(Json.Str(Range));
        if (Selected >= 0) b.Append(",\"selected\":").Append(Selected == 1 ? "true" : "false");
        if (Value.Length > 0) b.Append(",\"value\":").Append(Json.Str(Value));
        return b.Append("}").ToString();
    }
    public string GeoLine() {
        return "{\"key\":" + Json.Str(Key) + ",\"id\":" + Json.Str(Id) + ",\"rect\":[" + Rect.X + "," + Rect.Y + "," + Rect.Width + "," + Rect.Height +
               "],\"offscreen\":" + (Offscreen ? "true" : "false") + "}";
    }
}

public static class Json {
    public static string Str(string s) {
        if (s == null) return "null";
        var b = new StringBuilder("\"");
        foreach (char c in s) {
            switch (c) {
            case '"': b.Append("\\\""); break;
            case '\\': b.Append("\\\\"); break;
            case '\n': b.Append("\\n"); break;
            case '\r': b.Append("\\r"); break;
            case '\t': b.Append("\\t"); break;
            default:
                if (c < 0x20) b.Append("\\u").Append(((int)c).ToString("x4"));
                else b.Append(c);
                break;
            }
        }
        return b.Append("\"").ToString();
    }

    // The strings of a JSON array of strings, as Str writes them (the replay's tree changes).
    public static List<string> Strings(string array) {
        var o = new List<string>();
        int i = 0;
        while (i < array.Length) {
            if (array[i] != '"') { ++i; continue; }
            var b = new StringBuilder();
            for (++i; i < array.Length && array[i] != '"'; ++i) {
                if (array[i] != '\\' || i + 1 >= array.Length) { b.Append(array[i]); continue; }
                char c = array[++i];
                if (c == 'n') b.Append('\n');
                else if (c == 'r') b.Append('\r');
                else if (c == 't') b.Append('\t');
                else if (c == 'u' && i + 4 < array.Length) { b.Append((char)Convert.ToInt32(array.Substring(i + 1, 4), 16)); i += 4; }
                else b.Append(c);
            }
            ++i;
            o.Add(b.ToString());
        }
        return o;
    }
}

// The Ctl enum's names (src/launcher/ui/window_state.h), parsed so reports name controls; values inside a range
// (kLmuSetting + 5) are named after the range's start.
public static class Names {
    public static SortedDictionary<int, string> ByValue = new SortedDictionary<int, string>();
    public static Dictionary<string, int> ByName = new Dictionary<string, int>();
    public static string[] Tabs = { "Overview", "Picture", "Headset", "ModTab3", "ModTab4", "ModTab5", "Game", "Developer" };
    public static string[] Panes = { "Overview", "Picture", "Headset", "Game", "LmuGame", "Developer", "ModTab3", "ModTab4", "ModTab5" };

    public static void Load(string windowStateH, Dictionary<string, int> constants) {
        string text = File.ReadAllText(windowStateH);
        int start = text.IndexOf("enum Ctl {", StringComparison.Ordinal);
        int end = text.IndexOf("};", start, StringComparison.Ordinal);
        string body = text.Substring(start + 10, end - start - 10);
        body = Regex.Replace(body, @"//[^\n]*", "");
        var known = new Dictionary<string, int>(constants);
        int next = 0;
        foreach (string raw in body.Split(',')) {
            string tok = raw.Trim();
            if (tok.Length == 0) continue;
            string name = tok;
            int value = next;
            int eq = tok.IndexOf('=');
            if (eq > 0) {
                name = tok.Substring(0, eq).Trim();
                value = Eval(tok.Substring(eq + 1), known);
            }
            known[name] = value;
            ByName[name] = value;
            if (!ByValue.ContainsKey(value)) ByValue[value] = name;
            next = value + 1;
        }
        ByValue[-2] = "kMenuItem";
        ByName["kMenuItem"] = -2;
    }

    // "kModSetting0 + kModsMax * kModSettingsMax - 1": + and - of terms, a term a product of names and numbers.
    static int Eval(string expr, Dictionary<string, int> known) {
        int total = 0;
        foreach (Match m in Regex.Matches(expr, @"([+-]?)\s*([A-Za-z0-9_\s\*]+)")) {
            string term = m.Groups[2].Value.Trim();
            if (term.Length == 0) continue;
            int product = 1;
            foreach (string f in term.Split('*')) {
                string x = f.Trim();
                int n;
                if (int.TryParse(x, out n)) product *= n;
                else if (known.ContainsKey(x)) product *= known[x];
                else throw new Exception("Ctl enum: unknown name " + x + " in " + expr);
            }
            total += m.Groups[1].Value == "-" ? -product : product;
        }
        return total;
    }

    public static int Of(string name) {
        int v;
        if (!ByName.TryGetValue(name, out v)) throw new Exception("no Ctl named " + name);
        return v;
    }

    public static string Name(int value) {
        string exact;
        if (ByValue.TryGetValue(value, out exact)) return exact;
        string below = null;
        int at = 0;
        foreach (var kv in ByValue) {
            if (kv.Key > value) break;
            below = kv.Value;
            at = kv.Key;
        }
        return below == null ? "ctl" + value : below + "+" + (value - at);
    }

    public static string Map() {
        var b = new StringBuilder("{\n");
        bool first = true;
        foreach (var kv in ByValue) {
            b.Append(first ? "  " : ",\n  ").Append(Json.Str(kv.Key.ToString())).Append(": ").Append(Json.Str(kv.Value));
            first = false;
        }
        return b.Append("\n}\n").ToString();
    }
}

// What can differ between two runs of the same build and is not a function: listed in the run's normalised.md.
public static class Norm {
    public static readonly string[][] Rules = {
        new[] { @"\b\d{4}-\d{2}-\d{2}([ T]\d{2}:\d{2}(:\d{2})?)?\b", "<date>", "dates and date-times (session history, logs)" },
        new[] { @"\b\d{1,2}:\d{2}(:\d{2})?(\s?[AaPp]\.?[Mm]\.?)?", "<time>", "clock times (the clock preview, session times)" },
        new[] { @"\brun-\d{8}-\d{6}\b", "run-<time>", "run folder names (logs\\run-<time>)" },
    };
    public static List<string> Used = new List<string>();
    public static string Apply(string s) {
        if (string.IsNullOrEmpty(s)) return s ?? "";
        foreach (var r in Rules) {
            string n = Regex.Replace(s, r[0], r[1]);
            if (n != s && !Used.Contains(r[2])) Used.Add(r[2]);
            s = n;
        }
        return s;
    }
}

public class Session : IDisposable {
    public Process Proc;
    public IntPtr Hwnd;
    public AutomationElement Root;
    public uint Dpi = 96;
    // The DPI the launcher draws at, whatever the monitor's scale (0: the monitor's). Pinned, a screenshot of a client
    // size is always the same pixels (1440 x 900 at 144: 2160 x 1350), so captures made on different displays pair up.
    public static uint PinDpi = 144;
    public int W, H;  // the client size asked for, DIPs
    public string Log = "";
    CacheRequest cache;
    public static int KCtlGameTab, KTopTab, KPage, KMore, KCardMenu, KProfileMenu, KVersion, KSettings, KPanelClose,
        KSheetButton, KReportOpen, KColorCustom, KModDetails0, KModDetailsLast, KUndoChange, KUndoBadge;

    // A pop-up menu shows alone: its items (kMenuItem) and the window's own title bar.
    public static bool MenuOpen(List<El> els) {
        return els.Any(e => e.Ctl == -2) && els.All(e => e.Ctl == -2 || e.Ctl == int.MinValue);
    }

    public static void InitIds() {
        KCtlGameTab = Names.Of("kGameTab"); KTopTab = Names.Of("kTopTab"); KPage = Names.Of("kPage"); KMore = Names.Of("kMore");
        KCardMenu = Names.Of("kCardMenu"); KProfileMenu = Names.Of("kProfileMenu"); KVersion = Names.Of("kVersion");
        KSettings = Names.Of("kSettings"); KPanelClose = Names.Of("kPanelClose"); KSheetButton = Names.Of("kSheetButton");
        KReportOpen = Names.Of("kReportOpen"); KColorCustom = Names.Of("kColorCustom");
        KModDetails0 = Names.Of("kModDetails0"); KModDetailsLast = Names.Of("kModDetailsLast");
        KUndoChange = Names.Of("kUndoChange"); KUndoBadge = Names.Of("kUndoBadge");
    }

    public static Session Start(string exe, string theme) {
        Native.Dpi();
        var psi = new ProcessStartInfo(exe);
        psi.UseShellExecute = false;
        psi.WorkingDirectory = Path.GetDirectoryName(exe);
        var drop = new List<string>();
        foreach (string k in psi.EnvironmentVariables.Keys)
            if (k.StartsWith("SIM_QVFR_", StringComparison.OrdinalIgnoreCase)) drop.Add(k);
        foreach (string k in drop) psi.EnvironmentVariables.Remove(k);
        psi.EnvironmentVariables["SIM_QVFR_LAUNCHER_THEME"] = theme;
        var s = new Session();
        // Shown without the keyboard focus (SW_SHOWNOACTIVATE for its first ShowWindow): a key the user presses elsewhere
        // never reaches this hidden window (Return is its Launch), whatever was in front keeps the focus.
        var env = new StringBuilder();
        foreach (System.Collections.DictionaryEntry e in psi.EnvironmentVariables.Cast<System.Collections.DictionaryEntry>()
                     .OrderBy(e => (string)e.Key, StringComparer.OrdinalIgnoreCase))
            env.Append((string)e.Key).Append('=').Append((string)e.Value).Append('\0');
        env.Append('\0');
        var si = new Native.STARTUPINFO();
        si.cb = Marshal.SizeOf(typeof(Native.STARTUPINFO));
        si.flags = 0x1;  // STARTF_USESHOWWINDOW
        si.show = 4;     // SW_SHOWNOACTIVATE
        Native.PROCESS_INFORMATION pi;
        if (!Native.CreateProcessW(exe, new StringBuilder("\"" + exe + "\""), IntPtr.Zero, IntPtr.Zero, false, 0x400 /* UNICODE_ENVIRONMENT */,
                                   env.ToString(), psi.WorkingDirectory, ref si, out pi))
            throw new Exception("the launcher didn't start (error " + Marshal.GetLastWin32Error() + ")");
        Native.CloseHandle(pi.thread);
        Native.CloseHandle(pi.process);
        s.Proc = Process.GetProcessById(pi.pid);
        s.StartWatchdog();
        var sw = Stopwatch.StartNew();
        while (sw.ElapsedMilliseconds < 30000 && s.Hwnd == IntPtr.Zero) {
            Thread.Sleep(100);
            uint pid = (uint)s.Proc.Id;
            IntPtr found = IntPtr.Zero;
            Native.EnumWindows(delegate(IntPtr h, IntPtr l) {
                uint p;
                Native.GetWindowThreadProcessId(h, out p);
                if (p != pid || !Native.IsWindowVisible(h)) return true;
                var c = new StringBuilder(64);
                Native.GetClassNameW(h, c, 64);
                if (c.ToString() == "QvfrLauncher") { found = h; return false; }
                return true;
            }, IntPtr.Zero);
            s.Hwnd = found;
            if (s.Proc.HasExited) throw new Exception("the launcher exited at start (code " + s.Proc.ExitCode + ")");
        }
        if (s.Hwnd == IntPtr.Zero) { s.Kill(); throw new Exception("no launcher window within 30 s"); }
        s.Root = AutomationElement.FromHandle(s.Hwnd);
        s.cache = new CacheRequest();
        s.cache.AutomationElementMode = AutomationElementMode.Full;
        s.cache.TreeScope = TreeScope.Element;
        foreach (var p in new AutomationProperty[] {
                     AutomationElement.AutomationIdProperty, AutomationElement.NameProperty, AutomationElement.ControlTypeProperty,
                     AutomationElement.HelpTextProperty, AutomationElement.IsOffscreenProperty,
                     AutomationElement.BoundingRectangleProperty, AutomationElement.HasKeyboardFocusProperty,
                     AutomationElement.IsTogglePatternAvailableProperty, AutomationElement.IsRangeValuePatternAvailableProperty,
                     AutomationElement.IsSelectionItemPatternAvailableProperty, AutomationElement.IsValuePatternAvailableProperty,
                     TogglePattern.ToggleStateProperty, RangeValuePattern.ValueProperty, RangeValuePattern.MinimumProperty,
                     RangeValuePattern.MaximumProperty, SelectionItemPattern.IsSelectedProperty, ValuePattern.ValueProperty })
            s.cache.Add(p);
        return s;
    }

    // The window off every screen (left of the primary monitor, whose DPI it keeps), its client area w x h DIPs.
    public void SetSize(int w, int h) {
        Native.Dpi();
        W = w; H = h;
        Dpi = Native.GetDpiForWindow(Hwnd);
        if (Dpi == 0) Dpi = 96;
        if (PinDpi != 0 && PinDpi != Dpi) {
            if (!pinned) {
                try {
                    Pin(PinDpi);
                } catch (Exception x) {  // the window's own DPI then: its screenshots another size, said in the log
                    Log += x.Message + "\n";
                }
            }
            if (pinned) Dpi = PinDpi;
        }
        int cw = (int)Math.Round(w * Dpi / 96.0), ch = (int)Math.Round(h * Dpi / 96.0);
        var r = new Native.RECT { Left = 0, Top = 0, Right = cw, Bottom = ch };
        Native.AdjustWindowRectExForDpi(ref r, Native.WS_OVERLAPPEDWINDOW, false, 0, Dpi);
        int ww = r.Right - r.Left, wh = r.Bottom - r.Top;
        for (int attempt = 0; attempt < 3; ++attempt) {
            // SWP_NOSENDCHANGING: the launcher's minimum size (WM_GETMINMAXINFO) is in the monitor's DPI, so with the
            // scale pinned under the monitor's it would refuse 1024 x 768
            uint flags = Native.SWP_NOZORDER | Native.SWP_NOACTIVATE | (pinned ? Native.SWP_NOSENDCHANGING : 0);
            Native.SetWindowPos(Hwnd, IntPtr.Zero, -ww - 400, 0, ww, wh, flags);
            Native.RECT c;
            Native.GetClientRect(Hwnd, out c);
            if (c.Right == cw && c.Bottom == ch) break;
            ww += cw - c.Right;  // the frame differs from AdjustWindowRect's: grow or shrink by the gap
            wh += ch - c.Bottom;
        }
        {
            Native.RECT c;
            Native.GetClientRect(Hwnd, out c);
            if (c.Right != cw || c.Bottom != ch)
                Log += "client " + c.Right + " x " + c.Bottom + " px, not " + cw + " x " + ch + " (" + w + " x " + h + " DIPs at " + Dpi + " DPI)\n";
        }
        Native.PostMessageW(Hwnd, Native.WM_MOUSELEAVE, IntPtr.Zero, IntPtr.Zero);
        Native.RedrawWindow(Hwnd, IntPtr.Zero, IntPtr.Zero, 0x1 | 0x100);  // RDW_INVALIDATE | RDW_UPDATENOW: drawn at the new size
        Thread.Sleep(100);
    }

    // The launcher told its DPI changed to `dpi` (WM_DPICHANGED, as Windows does when a window moves to another
    // monitor: launcher_window.cpp sets the canvas to HIWORD(wParam) and takes the suggested rect). Its lParam points to
    // that rect, so the rect is written into the launcher's own memory first (a message's pointer isn't carried across
    // processes). Only this kit's own launcher process; Windows' scale settings are never touched. A real DPI change
    // (the window dragged to another monitor) would undo it: the window stays off screen, where none comes.
    bool pinned;
    void Pin(uint dpi) {
        Native.RECT wr;
        Native.GetWindowRect(Hwnd, out wr);
        var data = new byte[16];
        BitConverter.GetBytes(wr.Left).CopyTo(data, 0);
        BitConverter.GetBytes(wr.Top).CopyTo(data, 4);
        BitConverter.GetBytes(wr.Right).CopyTo(data, 8);
        BitConverter.GetBytes(wr.Bottom).CopyTo(data, 12);
        IntPtr mem = Native.VirtualAllocEx(Proc.Handle, IntPtr.Zero, (UIntPtr)16, 0x3000 /* MEM_COMMIT | MEM_RESERVE */, 0x04 /* PAGE_READWRITE */);
        if (mem == IntPtr.Zero)
            throw new Exception("could not pin the scale at " + dpi + " DPI (the window's: " + Native.GetDpiForWindow(Hwnd) +
                                ", launcher exited: " + Proc.HasExited + ", error " + Marshal.GetLastWin32Error() + ")");
        try {
            UIntPtr written;
            if (!Native.WriteProcessMemory(Proc.Handle, mem, data, (UIntPtr)16, out written))
                throw new Exception("could not pin the scale: the rect was not written");
            IntPtr result;
            Native.SendMessageTimeoutW(Hwnd, Native.WM_DPICHANGED, new IntPtr((int)(dpi << 16 | dpi)), mem, 0x2 /* SMTO_ABORTIFHUNG */, 5000, out result);
        } finally {
            Native.VirtualFreeEx(Proc.Handle, mem, UIntPtr.Zero, 0x8000 /* MEM_RELEASE */);
        }
        Dpi = dpi;
        pinned = true;
    }

    public List<El> Read() {
        var list = new List<El>();
        AutomationElementCollection all;
        for (int attempt = 0; ; ++attempt) {
            try {
                using (cache.Activate()) all = Root.FindAll(TreeScope.Children, Condition.TrueCondition);
                list.Clear();
                foreach (AutomationElement a in all) list.Add(From(a));
                return list;
            } catch (ElementNotAvailableException) {
                if (attempt > 20) throw;
                Thread.Sleep(30);  // a frame changed the tree under the read: again
            } catch (COMException) {
                if (attempt > 20) throw;
                Thread.Sleep(30);
            }
        }
    }

    static object Cached(AutomationElement a, AutomationProperty p) {
        object v = a.GetCachedPropertyValue(p, true);
        return v == AutomationElement.NotSupported ? null : v;
    }

    El From(AutomationElement a) {
        var e = new El();
        e.Id = (string)Cached(a, AutomationElement.AutomationIdProperty) ?? "";
        var m = Regex.Match(e.Id, @"^ctl(-?\d+)_(-?\d+)$");
        if (m.Success) {
            e.Ctl = int.Parse(m.Groups[1].Value);
            e.Opt = int.Parse(m.Groups[2].Value);
            e.Enum = Names.Name(e.Ctl);
        }
        var ct = Cached(a, AutomationElement.ControlTypeProperty) as ControlType;
        e.Type = ct == null ? "" : ct.ProgrammaticName.Replace("ControlType.", "");
        e.Name = Norm.Apply((string)Cached(a, AutomationElement.NameProperty) ?? "");
        e.Help = Norm.Apply((string)Cached(a, AutomationElement.HelpTextProperty) ?? "");
        object off = Cached(a, AutomationElement.IsOffscreenProperty);
        e.Offscreen = off is bool && (bool)off;
        object focus = Cached(a, AutomationElement.HasKeyboardFocusProperty);
        e.Focus = focus is bool && (bool)focus;
        object rect = Cached(a, AutomationElement.BoundingRectangleProperty);
        if (rect is System.Windows.Rect) {
            var r = (System.Windows.Rect)rect;
            if (!r.IsEmpty) {
                // Relative to the client area, in DIPs: the same wherever the window is.
                var o = new Native.POINT();
                Native.ClientToScreen(Hwnd, ref o);
                double k = 96.0 / Dpi;
                e.Rect = new Rectangle((int)Math.Round((r.X - o.X) * k), (int)Math.Round((r.Y - o.Y) * k),
                                       (int)Math.Round(r.Width * k), (int)Math.Round(r.Height * k));
            }
        }
        if (true.Equals(Cached(a, AutomationElement.IsTogglePatternAvailableProperty))) {
            object t = Cached(a, TogglePattern.ToggleStateProperty);
            e.Toggle = t == null ? "?" : t.ToString();
        }
        if (true.Equals(Cached(a, AutomationElement.IsRangeValuePatternAvailableProperty))) {
            e.Range = Cached(a, RangeValuePattern.ValueProperty) + "|" + Cached(a, RangeValuePattern.MinimumProperty) + "|" +
                      Cached(a, RangeValuePattern.MaximumProperty);
        }
        if (true.Equals(Cached(a, AutomationElement.IsSelectionItemPatternAvailableProperty))) {
            object sel = Cached(a, SelectionItemPattern.IsSelectedProperty);
            e.Selected = sel is bool && (bool)sel ? 1 : 0;
        }
        if (true.Equals(Cached(a, AutomationElement.IsValuePatternAvailableProperty)))
            e.Value = Norm.Apply((string)Cached(a, ValuePattern.ValueProperty) ?? "");
        return e;
    }

    public static string Signature(List<El> els, bool geometry) {
        var b = new StringBuilder();
        foreach (var e in els) {
            b.Append(e.Line());
            if (geometry) b.Append(e.Rect.ToString());
            b.Append('\n');
        }
        return b.ToString();
    }

    // The tree once it stopped changing: two reads in a row the same (geometry too), at least `minMs` after the
    // action, and changed from `before` unless `quietMs` passed without a change (an action that changes nothing).
    public List<El> Settle(string before = null, int minMs = 150, int quietMs = 600, int timeoutMs = 6000) {
        var sw = Stopwatch.StartNew();
        string last = null;
        List<El> els = null;
        int same = 0;
        while (true) {
            Thread.Sleep(sw.ElapsedMilliseconds < minMs ? (int)Math.Max(1, minMs - sw.ElapsedMilliseconds) : 50);
            els = Read();
            string sig = Signature(els, true);
            same = sig == last ? same + 1 : 0;
            last = sig;
            bool moved = before == null || sig != before;
            if (same >= 2 && (moved || sw.ElapsedMilliseconds >= quietMs)) return els;
            if (sw.ElapsedMilliseconds > timeoutMs) {
                Log += "settle timeout after " + timeoutMs + " ms\n";
                return els;
            }
        }
    }

    public List<El> Settle(List<El> before) { return Settle(before == null ? null : Signature(before, true)); }

    // The tree unchanged for `quietMs`: for what fills in from a worker (Settings' More games from Sim-QVFR, read from
    // the mods index online the first time the panel opens).
    public List<El> SettleQuiet(int quietMs = 1500, int timeoutMs = 20000) {
        var sw = Stopwatch.StartNew();
        var els = Read();
        string last = Signature(els, true);
        long since = 0;
        while (sw.ElapsedMilliseconds < timeoutMs) {
            Thread.Sleep(100);
            els = Read();
            string sig = Signature(els, true);
            if (sig != last) { last = sig; since = sw.ElapsedMilliseconds; }
            else if (sw.ElapsedMilliseconds - since >= quietMs) return els;
        }
        Log += "quiet settle timeout\n";
        return els;
    }

    AutomationElement Find(string id) {
        for (int attempt = 0; attempt < 10; ++attempt) {
            try {
                var a = Root.FindFirst(TreeScope.Children, new PropertyCondition(AutomationElement.AutomationIdProperty, id));
                if (a != null) return a;
            } catch (ElementNotAvailableException) {
            } catch (COMException) {
            }
            Thread.Sleep(40);
        }
        return null;
    }

    // Pressed, toggled or chosen through its pattern (accessibility.cpp: as a click would). False: not there.
    public bool Act(string id) {
        var a = Find(id);
        if (a == null) return false;
        try {
            object p;
            if (a.TryGetCurrentPattern(TogglePattern.Pattern, out p)) ((TogglePattern)p).Toggle();
            else if (a.TryGetCurrentPattern(SelectionItemPattern.Pattern, out p)) ((SelectionItemPattern)p).Select();
            else if (a.TryGetCurrentPattern(InvokePattern.Pattern, out p)) ((InvokePattern)p).Invoke();
            else return false;
            return true;
        } catch (ElementNotAvailableException) {
            return false;
        }
    }

    public bool SetRange(string id, double v) {
        var a = Find(id);
        object p;
        if (a == null || !a.TryGetCurrentPattern(RangeValuePattern.Pattern, out p)) return false;
        try {
            ((RangeValuePattern)p).SetValue(v);
            return true;
        } catch (Exception) {
            return false;
        }
    }

    public void Key(int vk) {
        Native.PostMessageW(Hwnd, Native.WM_KEYDOWN, new IntPtr(vk), new IntPtr(1));
        Native.PostMessageW(Hwnd, Native.WM_KEYUP, new IntPtr(vk), new IntPtr(unchecked((int)0xC0000001)));
    }

    public void Wheel(int notches) {
        long w = ((long)(short)(notches * 120)) << 16;
        Native.PostMessageW(Hwnd, Native.WM_MOUSEWHEEL, new IntPtr(w & 0xFFFFFFFFL), IntPtr.Zero);
    }

    // A screenful down (the wheel, 40 DIPs a notch); `moved` false at the bottom. Panels and pages list only what
    // shows (accessibility.cpp lists the last frame's hits), so the rest is read a screenful at a time.
    public List<El> ScrollDown(List<El> before, out bool moved) {
        int notches = Math.Max(1, (int)((H - 140) * 0.8 / 40));
        string b = Signature(before, true);
        Wheel(-notches);
        var after = Settle(b, 60, 300);
        moved = Signature(after, true) != b;
        return after;
    }

    // Back to the top: the wheel up (20 notches a message: a wheel delta is a short) until nothing moves.
    public void ScrollTop() {
        var before = Read();
        for (int i = 0; i < 40; ++i) {
            Wheel(20);
            var after = Settle(Signature(before, true), 60, 250);
            if (Signature(after, true) == Signature(before, true)) break;
            before = after;
        }
    }

    public bool Foreground() {
        if (Native.GetForegroundWindow() == Hwnd) return true;
        try { Root.SetFocus(); } catch (Exception) { }
        Thread.Sleep(150);
        if (Native.GetForegroundWindow() != Hwnd) Native.SetForegroundWindow(Hwnd);
        Thread.Sleep(100);
        return Native.GetForegroundWindow() == Hwnd;
    }

    // The client area as drawn (PrintWindow with PW_RENDERFULLCONTENT: the Direct2D content too).
    public Bitmap Capture() {
        Native.RECT wr, cr;
        Native.GetWindowRect(Hwnd, out wr);
        Native.GetClientRect(Hwnd, out cr);
        var o = new Native.POINT();
        Native.ClientToScreen(Hwnd, ref o);
        int ww = wr.Right - wr.Left, wh = wr.Bottom - wr.Top;
        using (var full = new Bitmap(ww, wh, PixelFormat.Format32bppArgb)) {
            using (var g = Graphics.FromImage(full)) {
                IntPtr dc = g.GetHdc();
                Native.PrintWindow(Hwnd, dc, 2);
                g.ReleaseHdc(dc);
            }
            var clip = new Rectangle(o.X - wr.Left, o.Y - wr.Top, cr.Right, cr.Bottom);
            var bmp = full.Clone(clip, PixelFormat.Format24bppRgb);
            return bmp;
        }
    }

    // A capture once two in a row are the same: after a resize the window shows the old size's frame until it has
    // drawn the new one, and a More opens with a short slide.
    public Bitmap StableCapture() {
        Bitmap prev = Capture();
        string ph = Util.BitmapSha(prev);
        for (int i = 0; i < 25; ++i) {
            Thread.Sleep(60);
            Bitmap cur = Capture();
            string ch = Util.BitmapSha(cur);
            prev.Dispose();
            if (ch == ph) return cur;
            prev = cur;
            ph = ch;
        }
        Log += "capture never settled\n";
        return prev;
    }

    public void Kill() {
        watching = false;
        try { if (Proc != null && !Proc.HasExited) { Proc.Kill(); Proc.WaitForExit(10000); } } catch (Exception) { }
    }

    // Never a game from the kit: any process this launcher starts (a game its Launch would start, Explorer for a folder)
    // is stopped at once and said in the log. The kit's launchers are only ever read and clicked through, never launched
    // from.
    volatile bool watching;
    public static string WatchdogLog = "";
    void StartWatchdog() {
        watching = true;
        int pid = Proc.Id;
        var t = new Thread(() => {
            while (watching) {
                IntPtr snap = Native.CreateToolhelp32Snapshot(0x2 /* TH32CS_SNAPPROCESS */, 0);
                if (snap != IntPtr.Zero && snap != new IntPtr(-1)) {
                    var e = new Native.PROCESSENTRY32();
                    e.size = Marshal.SizeOf(typeof(Native.PROCESSENTRY32));
                    for (bool ok = Native.Process32FirstW(snap, ref e); ok; ok = Native.Process32NextW(snap, ref e)) {
                        if (e.parent != pid || e.pid == pid) continue;
                        try {
                            Process.GetProcessById(e.pid).Kill();
                            lock (typeof(Session)) WatchdogLog += DateTime.Now.ToString("HH:mm:ss") + " stopped " + e.exe + " (" + e.pid +
                                                                 "), started by the kit's launcher " + pid + "\n";
                        } catch (Exception) { }
                    }
                    Native.CloseHandle(snap);
                }
                Thread.Sleep(200);
            }
        });
        t.IsBackground = true;
        t.Start();
    }

    public void Dispose() { Kill(); }
}

public static class Util {
    public static string Sha(byte[] data) {
        using (var h = SHA256.Create()) return BitConverter.ToString(h.ComputeHash(data)).Replace("-", "").ToLowerInvariant();
    }
    public static string FileSha(string path) { return File.Exists(path) ? Sha(File.ReadAllBytes(path)) : "missing"; }
    public static string BitmapSha(Bitmap b) {
        var d = b.LockBits(new Rectangle(0, 0, b.Width, b.Height), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        try {
            var bytes = new byte[d.Stride * b.Height];
            Marshal.Copy(d.Scan0, bytes, 0, bytes.Length);
            return Sha(bytes);
        } finally {
            b.UnlockBits(d);
        }
    }
    public static void Write(string path, string text) {
        Directory.CreateDirectory(Path.GetDirectoryName(path));
        File.WriteAllText(path, text, new UTF8Encoding(false));
    }
}

// What the explorer reports for each state it reaches.
public enum Kind { Page, More, Menu, Panel, Startup }

public interface IVisitor {
    // `parts`: what shows at the top, then each screenful further down (a page or panel lists only what shows).
    void Visit(Session s, string key, Kind kind, List<List<El>> parts);
}

// Walks the launcher: every game on the rail, each top tab and page of the strip under it; on each page its Mores (one
// open at a time) and its cards' ⋯ menus; then per game the profile menu and the panels (About, Settings and what it
// opens, Manage profiles, Report an issue, Colour). Each state is read once from the top to the bottom (Scan), and
// what is on it (Mores, menus, buttons that open panels) comes from that read.
public class Explorer {
    public Session S;
    public IVisitor V;
    public List<string> Unreached = new List<string>();
    public List<string> Visited = new List<string>();
    public bool Mores = true, CardMenus = true, Panels = true;
    public string Where = "";  // the state being walked, for Unreached

    public Explorer(Session s, IVisitor v) { S = s; V = v; }

    static List<int> Opts(List<El> els, int ctl) {
        var l = new List<int>();
        foreach (var e in els)
            if (e.Ctl == ctl && !l.Contains(e.Opt)) l.Add(e.Opt);
        return l;
    }

    static List<int> Opts(List<List<El>> parts, int ctl) {
        var l = new List<int>();
        foreach (var p in parts)
            foreach (int o in Opts(p, ctl))
                if (!l.Contains(o)) l.Add(o);
        return l;
    }

    static string Id(int ctl, int opt) { return "ctl" + ctl + "_" + opt; }

    // The state from the top to the bottom, a screenful at a time; back at the top after.
    public List<List<El>> Scan(List<El> els, Kind kind) {
        var parts = new List<List<El>> { els };
        if (kind == Kind.Page || kind == Kind.Panel || kind == Kind.More) {
            var cur = els;
            for (int i = 0; i < 40; ++i) {
                bool moved;
                cur = S.ScrollDown(cur, out moved);
                if (!moved) break;
                parts.Add(cur);
            }
            if (parts.Count > 1) S.ScrollTop();
        }
        return parts;
    }

    List<List<El>> Visit(string key, Kind kind, List<El> els) {
        Where = key;
        Visited.Add(key);
        var parts = Scan(els, kind);
        if (V != null) V.Visit(S, key, kind, parts);
        return parts;
    }

    public List<El> Do(string id, List<El> before) {
        if (!S.Act(id)) {
            var m = Regex.Match(id, @"^ctl(-?\d+)_");
            Unreached.Add(Where + ": " + id + (m.Success ? " " + Names.Name(int.Parse(m.Groups[1].Value)) : "") + " (not showing)");
            return before;
        }
        return S.Settle(before);
    }

    // `id` pressed wherever it is, from the top: scrolled down to when it isn't showing (`scrolled` then).
    public List<El> DoAnywhere(string id, List<El> els, out bool scrolled) {
        scrolled = false;
        for (int i = 0; i < 40 && !els.Any(e => e.Id == id); ++i) {
            bool moved;
            els = S.ScrollDown(els, out moved);
            if (!moved) break;
            scrolled = true;
        }
        return Do(id, els);
    }

    public List<El> Top() {
        S.ScrollTop();
        return S.Settle();
    }

    public List<El> Escape(List<El> before) {
        S.Key(0x1B);
        return S.Settle(before);
    }

    static bool Has(List<El> els, int ctl) { return els.Any(e => e.Ctl == ctl); }
    static bool MenuOpen(List<El> els) { return Session.MenuOpen(els); }

    public void Run(List<int> onlyGames) {
        var els = S.Settle();
        // Whatever opens by itself at the start (a sheet, the game picker): recorded, then answered with Escape.
        for (int i = 0; i < 3 && (Has(els, Session.KSheetButton) || MenuOpen(els)); ++i) {
            Visit("startup" + i, Kind.Startup, els);
            els = Escape(els);
        }
        var games = Opts(els, Session.KCtlGameTab);
        foreach (int g in games) {
            if (onlyGames != null && onlyGames.Count > 0 && !onlyGames.Contains(g)) continue;
            Where = "g" + g.ToString("00");
            els = Do(Id(Session.KCtlGameTab, g), els);
            string gk = "g" + g.ToString("00");
            int reportTab = -1, reportPage = -1, reportOpt = -1;
            foreach (int t in Opts(els, Session.KTopTab)) {
                els = Do(Id(Session.KTopTab, t), els);
                var pages = Opts(els, Session.KPage);
                if (pages.Count == 0) pages.Add(-1);
                foreach (int p in pages) {
                    if (p >= 0) els = Do(Id(Session.KPage, p), els);
                    string key = gk + "__t" + t + "-" + Names.Tabs[Math.Max(0, Math.Min(t, Names.Tabs.Length - 1))] +
                                 (p >= 0 ? "__p" + p + "-" + Names.Panes[Math.Max(0, Math.Min(p, Names.Panes.Length - 1))] : "");
                    List<List<El>> parts;
                    els = Page(key, els, out parts);
                    var report = Opts(parts, Session.KReportOpen);
                    if (reportTab < 0 && report.Count > 0) { reportTab = t; reportPage = p; reportOpt = report[0]; }
                }
            }
            if (!Panels) continue;
            // From the first tab (Overview): the profile menu and the panels.
            els = Do(Id(Session.KTopTab, 0), els);
            els = Do(Id(Session.KProfileMenu, -1), els);
            if (MenuOpen(els)) {
                Visit(gk + "__menu-profile", Kind.Menu, els);
                // Manage profiles…: the menu's second-to-last item (… Save, Paste, Manage, | Restore defaults).
                var items = els.Where(e => e.Type == "MenuItem").ToList();
                els = Escape(els);
                if (items.Count >= 2) {
                    els = Do(Id(Session.KProfileMenu, -1), els);
                    els = Do(items[items.Count - 2].Id, els);
                    els = Panel(gk + "__panel-profiles", els);
                }
            } else Unreached.Add(gk + " profile menu");
            els = Do(Id(Session.KVersion, -1), els);
            els = Panel(gk + "__panel-about", els);
            els = Do(Id(Session.KSettings, -1), els);
            els = S.SettleQuiet();
            if (Has(els, Session.KPanelClose)) {
                var parts = Visit(gk + "__panel-settings", Kind.Panel, els);
                els = PanelMores(gk + "__panel-settings", els, parts);
                // each mod's Details (over the panel)
                for (int c = Session.KModDetails0; c <= Session.KModDetailsLast; ++c) {
                    if (Opts(parts, c).Count == 0) continue;
                    bool scrolled;
                    els = DoAnywhere(Id(c, -1), els, out scrolled);
                    Visit(gk + "__panel-settings__details-" + Names.Name(c), Kind.Panel, els);
                    els = Escape(els);
                    if (scrolled) els = Top();
                }
                // The game's colour: its menu on the Games card (the presets, Custom… last), then the colour panel.
                int kColorGame = Names.Of("kColorGame");
                if (Opts(parts, kColorGame).Contains(g)) {
                    bool scrolled;
                    els = DoAnywhere(Id(kColorGame, g), els, out scrolled);
                    if (MenuOpen(els)) {
                        Visit(gk + "__panel-settings__menu-color", Kind.Menu, els);
                        var items = els.Where(e => e.Type == "MenuItem").ToList();
                        els = Do(items[items.Count - 1].Id, els);
                        els = Panel(gk + "__panel-color", els);
                    } else Unreached.Add(gk + " colour menu (did not open)");
                } else Unreached.Add(gk + " colour menu (no " + Id(kColorGame, g) + " in Settings)");
                els = ClosePanel(els);
            } else Unreached.Add(gk + " settings panel");
            if (reportTab >= 0) {
                els = Do(Id(Session.KTopTab, reportTab), els);
                if (reportPage >= 0) els = Do(Id(Session.KPage, reportPage), els);
                bool scrolled;
                els = DoAnywhere(Id(Session.KReportOpen, reportOpt), els, out scrolled);
                els = Panel(gk + "__panel-report", els);
            } else Unreached.Add(gk + " report panel (no Report an issue\u2026 button found)");
        }
    }

    List<El> Panel(string key, List<El> els) {
        if (!Has(els, Session.KPanelClose)) {
            Unreached.Add(key + " (no panel opened)");
            return els;
        }
        var parts = Visit(key, Kind.Panel, els);
        els = PanelMores(key, els, parts);
        return ClosePanel(els);
    }

    List<El> ClosePanel(List<El> els) {
        for (int i = 0; i < 3 && Has(els, Session.KPanelClose); ++i)
            els = Do(Id(Session.KPanelClose, els.First(e => e.Ctl == Session.KPanelClose).Opt), els);
        return els;
    }

    // Each More (from the state's read), opened and read from the top, then closed.
    List<El> MoresOf(string key, List<El> els, List<List<El>> parts) {
        foreach (int m in Opts(parts, Session.KMore)) {
            bool scrolled;
            els = DoAnywhere(Id(Session.KMore, m), els, out scrolled);
            if (scrolled) els = Top();
            Visit(key + "__more" + m.ToString("00"), Kind.More, els);
            els = DoAnywhere(Id(Session.KMore, m), els, out scrolled);  // closed again
            if (scrolled) els = Top();
        }
        return els;
    }

    List<El> PanelMores(string key, List<El> els, List<List<El>> parts) {
        return Mores ? MoresOf(key, els, parts) : els;
    }

    List<El> Page(string key, List<El> els, out List<List<El>> parts) {
        parts = Visit(key, Kind.Page, els);
        if (Mores) els = MoresOf(key, els, parts);
        if (CardMenus)
            foreach (int c in Opts(parts, Session.KCardMenu)) {
                bool scrolled;
                els = DoAnywhere(Id(Session.KCardMenu, c), els, out scrolled);
                if (MenuOpen(els)) {
                    Visit(key + "__cardmenu" + c.ToString("00"), Kind.Menu, els);
                    els = Escape(els);
                } else Unreached.Add(key + " card menu " + c + " (no menu opened)");
                if (scrolled) els = Top();
            }
        return els;
    }
}

// Dumps (functional lines; geometry apart), Tab orders and screenshots of every state.
public class Capture : IVisitor {
    public string Out, Tag;               // the run folder, and this pass's "<lang>-<theme>"
    public bool Dumps = true, TabWalk = false;
    public int[][] Sizes = new int[0][];  // screenshots at these client sizes (DIPs); empty: none
    public int[] DumpSize = { 1440, 900 };
    public bool ShotMores = true, ShotMenus = true;
    public int Shots, Elements, States;
    public List<string> Notes = new List<string>();

    public void Visit(Session s, string key, Kind kind, List<List<El>> parts) {
        ++States;
        var els = parts[0];
        if (Dumps) {
            var b = new StringBuilder();
            var g = new StringBuilder();
            for (int i = 0; i < parts.Count; ++i) {
                if (i > 0) {
                    b.Append("{\"scrolled\":").Append(i).Append("}\n");
                    g.Append("{\"scrolled\":").Append(i).Append("}\n");
                }
                foreach (var e in parts[i]) {
                    b.Append(e.Line()).Append('\n');
                    g.Append(e.GeoLine()).Append('\n');
                }
                Elements += parts[i].Count;
            }
            Util.Write(Path.Combine(Out, "dumps", Tag, key + ".jsonl"), b.ToString());
            Util.Write(Path.Combine(Out, "geometry", Tag, key + ".jsonl"), g.ToString());
        }
        if (TabWalk && (kind == Kind.Page || kind == Kind.Panel)) Walk(s, key, els);
        if (Sizes.Length > 0 && !(kind == Kind.More && !ShotMores) && !(kind == Kind.Menu && !ShotMenus)) {
            bool scroll = kind != Kind.Menu && kind != Kind.Startup;
            bool onlyMain = kind == Kind.Menu || kind == Kind.More;  // a menu stays where it opened; Mores at the main size
            foreach (var size in Sizes) {
                if (onlyMain && (size[0] != DumpSize[0] || size[1] != DumpSize[1])) continue;
                if (s.W != size[0] || s.H != size[1]) { s.SetSize(size[0], size[1]); s.Settle(); }
                Screens(s, Path.Combine(Out, "shots", Tag + "-" + size[0] + "x" + size[1]), key, scroll);
            }
            if (s.W != DumpSize[0] || s.H != DumpSize[1]) { s.SetSize(DumpSize[0], DumpSize[1]); s.Settle(); }
        }
    }
    // Each screenful from the top: the wheel moves the page (or the open panel) 40 DIPs a notch.
    void Screens(Session s, string folder, string key, bool scroll) {
        Directory.CreateDirectory(folder);
        int notches = Math.Max(1, (int)((s.H - 140) * 0.8 / 40));
        string last = null;
        for (int n = 0; n < 40; ++n) {
            using (var bmp = s.StableCapture()) {
                string sha = Util.BitmapSha(bmp);
                if (sha == last) break;
                last = sha;
                bmp.Save(Path.Combine(folder, key + "__s" + n.ToString("00") + ".png"), ImageFormat.Png);
                ++Shots;
            }
            if (!scroll) break;
            var before = s.Read();
            s.Wheel(-notches);
            s.Settle(Session.Signature(before, true), 120, 400);
        }
        if (scroll && last != null && Directory.GetFiles(folder, key + "__s01.png").Length > 0) s.ScrollTop();
    }

    // The keyboard's Tab order: the focused element after each Tab, until it comes round again.
    void Walk(Session s, string key, List<El> els) {
        if (!s.Foreground()) {
            Notes.Add("tab walk " + key + ": the window could not be brought to the front");
            return;
        }
        var stops = new List<string>();
        string first = null;
        var cur = els;
        string prev = null;
        for (int i = 0; i < 300; ++i) {
            s.Key(0x09);
            // the focus moves (and the page scrolls to it) in one paint: read until it moved, then once more
            var sw = Stopwatch.StartNew();
            string id = prev;
            while (sw.ElapsedMilliseconds < 500) {
                Thread.Sleep(30);
                cur = s.Read();
                var f0 = cur.FirstOrDefault(e => e.Focus);
                id = f0 == null ? "(none)" : f0.Key + " " + Json.Str(f0.Name);
                if (id != prev) break;
            }
            Thread.Sleep(40);
            cur = s.Read();
            if (!s.Foreground()) { Notes.Add("tab walk " + key + ": lost the front at stop " + i); break; }
            var f = cur.FirstOrDefault(e => e.Focus);
            id = f == null ? "(none)" : f.Key + " " + Json.Str(f.Name);
            if (f != null && f.Enum.Length == 0) {
                // a native field (Report an issue's description, a sheet's name) took the keyboard: its own Tab
                // handling from here, which keys posted to the window can't follow
                stops.Add("(the keyboard went to a native " + f.Type + " field: the walk ends)");
                break;
            }
            prev = id;
            // round once the first stop an element has the focus at comes again ("(none)": a stop with no element, such
            // as an ⓘ, which screen readers skip)
            if (first == null) { if (id != "(none)") first = id; }
            else if (id == first) break;
            stops.Add(id);
        }
        Util.Write(Path.Combine(Out, "dumps", Tag + "-tab", key + ".txt"), string.Join("\n", stops) + "\n");
    }
}

// Acts on every setting control of every page (and of the Settings and About panels, and the profile menu), records
// after each action the ini files' SHA-256 and the tree's changes. Never presses anything on the denylist.
public class Replay {
    public Session S;
    public string IniFolder, OutFile;
    public HashSet<string> Deny = new HashSet<string>();         // Ctl enum names (a range by its start: kModRemove0)
    public List<string> DenyItems = new List<string>();          // pop-up items by their (English) name, regex
    public HashSet<string> Buttons = new HashSet<string>();      // buttons pressed (setting buttons only)
    public int Actions, Sheets, Menus;
    public List<string> Skipped = new List<string>();
    StreamWriter w;
    int step;
    string lastIni = "";

    bool Denied(El e) {
        if (e.Enum.Length == 0) return true;
        string baseName = e.Enum.Contains("+") ? e.Enum.Substring(0, e.Enum.IndexOf('+')) : e.Enum;
        if (Deny.Contains(e.Enum) || Deny.Contains(baseName)) return true;
        // the end of a range (kModRemoveLast) is in its range
        foreach (string d in Deny)
            if (d.EndsWith("0") && baseName.StartsWith(d.Substring(0, d.Length - 1)) && baseName.EndsWith("Last")) return true;
        return false;
    }

    string IniState() {
        var b = new StringBuilder();
        b.Append("sim-qvfr.ini=").Append(Util.FileSha(Path.Combine(IniFolder, "sim-qvfr.ini")));
        string games = Path.Combine(IniFolder, "games");
        if (Directory.Exists(games))
            foreach (string f in Directory.GetFiles(games, "*.ini").OrderBy(x => x, StringComparer.Ordinal))
                b.Append(" games/").Append(Path.GetFileName(f)).Append('=').Append(Util.FileSha(f));
        return b.ToString();
    }

    // The undo bar (shell.cpp undo_bar: what the last change changed, and its Undo) shows for 8 s after a change, at the
    // page's bottom (44 DIPs high, 24 above the bottom): whether a read still has it depends on timing, not on a function.
    bool UndoBar(El e) {
        if (e.Ctl == Session.KUndoChange || e.Ctl == Session.KUndoBadge) return true;
        return e.Type == "Text" && e.Rect.Height == 44 && Math.Abs(e.Rect.Y - (S.H - 68)) <= 1;
    }

    List<string> Lines(List<El> els) {
        return els.Where(e => !UndoBar(e)).Select(e => e.Line()).ToList();
    }

    // Line changes from `a` to `b` (an LCS diff; the trees are a few hundred lines).
    static List<string> Diff(List<string> a, List<string> b) {
        int n = a.Count, m = b.Count;
        var d = new int[n + 1, m + 1];
        for (int i = n - 1; i >= 0; --i)
            for (int j = m - 1; j >= 0; --j)
                d[i, j] = a[i] == b[j] ? d[i + 1, j + 1] + 1 : Math.Max(d[i + 1, j], d[i, j + 1]);
        var o = new List<string>();
        int x = 0, y = 0;
        while (x < n && y < m) {
            if (a[x] == b[y]) { ++x; ++y; }
            else if (d[x + 1, y] >= d[x, y + 1]) o.Add("-" + a[x++]);
            else o.Add("+" + b[y++]);
        }
        while (x < n) o.Add("-" + a[x++]);
        while (y < m) o.Add("+" + b[y++]);
        return o;
    }

    // Waits for the save: the tree settled and the ini files unchanged over two reads.
    List<El> AfterAction(List<El> before) {
        var els = S.Settle(before);
        string a = IniState();
        for (int i = 0; i < 20; ++i) {
            Thread.Sleep(150);
            string b = IniState();
            if (a == b) break;
            a = b;
        }
        return els;
    }

    void Record(string page, string action, El target, string arg, List<El> before, List<El> after) {
        ++Actions;
        string ini = IniState();
        var b = new StringBuilder("{");
        b.Append("\"step\":").Append(step++);
        b.Append(",\"page\":").Append(Json.Str(page));
        b.Append(",\"action\":").Append(Json.Str(action));
        b.Append(",\"key\":").Append(Json.Str(target == null ? "" : target.Key));
        b.Append(",\"name\":").Append(Json.Str(target == null ? "" : target.Name));
        b.Append(",\"arg\":").Append(Json.Str(arg ?? ""));
        b.Append(",\"ini_changed\":").Append(ini != lastIni ? "true" : "false");
        b.Append(",\"ini\":").Append(Json.Str(ini));
        b.Append(",\"tree\":[");
        bool first = true;
        foreach (string d in Diff(Lines(before), Lines(after))) {
            b.Append(first ? "" : ",").Append(Json.Str(d));
            first = false;
        }
        b.Append("]}");
        w.WriteLine(b.ToString());
        w.Flush();
        lastIni = ini;
    }

    static bool MenuOpen(List<El> els) { return Session.MenuOpen(els); }
    static bool SheetOpen(List<El> els) { return els.Any(e => e.Ctl == Session.KSheetButton); }

    public bool InPanel;  // replaying a panel's own controls: a panel open is expected, not unwound

    // A sheet, a menu or (outside a panel's replay) a panel the action opened: recorded, then answered with Escape (a
    // sheet's Cancel) or the panel's close button.
    List<El> Unwind(string page, List<El> els) {
        for (int i = 0; i < 6; ++i) {
            var close = els.FirstOrDefault(e => e.Ctl == Session.KPanelClose);
            if (!SheetOpen(els) && !MenuOpen(els) && !InPanel && close != null) {
                string cid = close.Id;
                S.Act(cid);
                var after = AfterAction(els);
                Record(page, "panel-close", close, "", els, after);
                els = after;
                continue;
            }
            else if (SheetOpen(els)) {
                ++Sheets;
                var after = Esc(els);
                Record(page, "sheet-escape", null, string.Join(" | ", els.Where(e => e.Ctl == Session.KSheetButton).Select(e => e.Name)), els, after);
                els = after;
            } else if (MenuOpen(els)) {
                var after = Esc(els);
                Record(page, "menu-escape", null, "", els, after);
                els = after;
            } else break;
        }
        return els;
    }

    List<El> Esc(List<El> els) {
        S.Key(0x1B);
        return AfterAction(els);
    }

    List<El> Act(string page, string action, El target, string arg, List<El> before, Func<bool> doIt) {
        if (!doIt()) {
            Skipped.Add(page + " " + action + " " + target.Key + " (not available)");
            return before;
        }
        var after = AfterAction(before);
        Record(page, action, target, arg, before, after);
        return Unwind(page, after);
    }

    El Fresh(List<El> els, string id) { return els.FirstOrDefault(e => e.Id == id); }

    public void Open(string outFile) {
        OutFile = outFile;
        Directory.CreateDirectory(Path.GetDirectoryName(outFile));
        w = new StreamWriter(outFile, false, new UTF8Encoding(false));
        lastIni = IniState();
    }

    public void Close() { if (w != null) w.Close(); }

    // Every setting control on the page now shown (its Mores opened first), in drawn order.
    public List<El> Page(string page, List<El> els) {
        // open every More, so the controls behind them show
        foreach (var m in els.Where(e => e.Ctl == Session.KMore).Select(e => e.Id).Distinct().ToList()) {
            S.Act(m);
            els = S.Settle(els);
        }
        var done = new HashSet<string>();
        seen = new Dictionary<string, string>();
        for (int screen = 0; screen < 40; ++screen) {
            els = Screen(page, els, done);
            bool moved;
            els = S.ScrollDown(els, out moved);
            if (!moved) break;
        }
        foreach (var kv in seen)
            if (!done.Contains(kv.Key)) Skipped.Add(page + " " + kv.Value + " (moved away before its turn: an earlier action changed the page)");
        S.ScrollTop();
        return S.Settle();
    }

    Dictionary<string, string> seen;

    // The setting controls showing now that weren't acted on yet.
    List<El> Screen(string page, List<El> els, HashSet<string> done) {
        var targets = els.Where(e => e.Ctl >= 0 && e.Type != "Text").ToList();
        foreach (var t0 in targets) {
            if (done.Contains(t0.Id)) continue;
            done.Add(t0.Id);
            var t = Fresh(els, t0.Id);
            if (t == null) { done.Remove(t0.Id); seen[t0.Id] = t0.Key; continue; }  // moved off the screen: a later screenful
            if (Denied(t)) { Skipped.Add(page + " " + t.Key + " (denylist)"); continue; }
            string id = t.Id;
            if (t.Type == "CheckBox") {
                els = Act(page, "toggle", t, "", els, () => S.Act(id));
                var back = Fresh(els, id) ?? t;
                els = Act(page, "toggle-back", back, "", els, () => S.Act(id));
            } else if (t.Type == "Slider") {
                var r = t.Range.Split('|');
                double v, lo, hi;
                if (r.Length != 3 || !double.TryParse(r[0], out v) || !double.TryParse(r[1], out lo) || !double.TryParse(r[2], out hi)) {
                    Skipped.Add(page + " " + id + " (no range)");
                    continue;
                }
                els = Act(page, "slider-min", t, lo.ToString(), els, () => S.SetRange(id, lo));
                els = Act(page, "slider-max", t, hi.ToString(), els, () => S.SetRange(id, hi));
                els = Act(page, "slider-back", t, v.ToString(), els, () => S.SetRange(id, v));
            } else if (t.Type == "RadioButton") {
                // a segment's options: each chosen in turn, then the one chosen at first again
                var group = els.Where(e => e.Ctl == t.Ctl && e.Type == "RadioButton").ToList();
                foreach (var g in group) done.Add(g.Id);
                var chosen = group.FirstOrDefault(g => g.Selected == 1);
                foreach (var g in group) {
                    if (chosen != null && g.Id == chosen.Id) continue;
                    string gid = g.Id;
                    els = Act(page, "choose", g, "", els, () => S.Act(gid));
                }
                if (chosen != null) {
                    string cid = chosen.Id;
                    els = Act(page, "choose-back", chosen, "", els, () => S.Act(cid));
                }
            } else if (t.Type == "ComboBox") {
                els = Popup(page, t, els);
            } else if (t.Type == "Button" && Buttons.Contains(t.Enum.Contains("+") ? t.Enum.Substring(0, t.Enum.IndexOf('+')) : t.Enum)) {
                els = Popup(page, t, els);  // pressed; a menu it opens has each item chosen
            } else {
                Skipped.Add(page + " " + id + " " + t.Enum + " " + t.Type + " (not a setting control)");
            }
        }
        return els;
    }

    // Every game: each tab and page, then the profile menu (from Overview), About's and Settings' own controls.
    public void RunAll(Explorer nav, List<int> only) {
        var els = S.Settle();
        els = Unwind("startup", els);
        var games = els.Where(e => e.Ctl == Session.KCtlGameTab).Select(e => e.Opt).Distinct().ToList();
        foreach (int g in games) {
            if (only != null && only.Count > 0 && !only.Contains(g)) continue;
            string gk = "g" + g.ToString("00");
            els = nav.Do("ctl" + Session.KCtlGameTab + "_" + g, els);
            var tabs = els.Where(e => e.Ctl == Session.KTopTab).Select(e => e.Opt).Distinct().ToList();
            foreach (int t in tabs) {
                els = nav.Do("ctl" + Session.KTopTab + "_" + t, els);
                var pages = els.Where(e => e.Ctl == Session.KPage).Select(e => e.Opt).Distinct().ToList();
                if (pages.Count == 0) pages.Add(-1);
                foreach (int p in pages) {
                    if (p >= 0) els = nav.Do("ctl" + Session.KPage + "_" + p, els);
                    string key = gk + "__t" + t + "-" + Names.Tabs[Math.Max(0, Math.Min(t, 7))] +
                                 (p >= 0 ? "__p" + p + "-" + Names.Panes[Math.Max(0, Math.Min(p, 8))] : "");
                    els = Page(key, els);
                }
            }
            els = nav.Do("ctl" + Session.KTopTab + "_0", els);
            var menu = els.FirstOrDefault(e => e.Ctl == Session.KProfileMenu);
            if (menu != null) els = Popup(gk + "__menu-profile", menu, els);
            foreach (var panel in new[] { Session.KVersion, Session.KSettings }) {
                els = nav.Do("ctl" + panel + "_-1", els);
                els = S.SettleQuiet();
                if (!els.Any(e => e.Ctl == Session.KPanelClose)) { Skipped.Add(gk + " panel " + Names.Name(panel) + " did not open"); continue; }
                InPanel = true;
                els = Page(gk + "__panel-" + (panel == Session.KVersion ? "about" : "settings"), els);
                InPanel = false;
                els = Unwind(gk + "__panel", els);
            }
        }
    }

    // A pop-up: opened, each item (not denied) chosen in turn from it opened again, then the first chosen item again.
    public List<El> Popup(string page, El t, List<El> els) {
        string id = t.Id;
        if (!S.Act(id)) { Skipped.Add(page + " " + id + " (pop-up not available)"); return els; }
        var menu = S.Settle(els);
        if (!MenuOpen(menu)) {
            Record(page, "press", t, "", els, menu);
            return Unwind(page, menu);
        }
        ++Menus;
        var items = menu.Where(e => e.Type == "MenuItem").ToList();
        var chosen = items.FirstOrDefault(e => e.Selected == 1 || e.Name.EndsWith(", chosen"));
        Record(page, "open", t, string.Join(" | ", items.Select(e => e.Name)), els, menu);
        els = Esc(menu);
        foreach (var item in items) {
            bool denied = DenyItems.Any(rx => Regex.IsMatch(item.Name, rx));
            if (denied) { Skipped.Add(page + " " + id + " item " + Json.Str(item.Name) + " (denylist)"); continue; }
            if (chosen != null && item.Id == chosen.Id) continue;
            els = ChooseItem(page, t, item, els);
        }
        if (chosen != null) els = ChooseItem(page, t, chosen, els);
        return els;
    }

    List<El> ChooseItem(string page, El t, El item, List<El> els) {
        if (!S.Act(t.Id)) { Skipped.Add(page + " " + t.Id + " (pop-up gone)"); return els; }
        var menu = S.Settle(els);
        if (!MenuOpen(menu)) { Skipped.Add(page + " " + t.Id + " (menu did not open again)"); return Unwind(page, menu); }
        string iid = item.Id;
        return Act(page, "item", t, item.Name, menu, () => S.Act(iid));
    }
}

// Two run folders: functional parts must be the same; screenshots side by side.
public static class Compare {
    public static int Run(string a, string b, string outDir, string kitNote) {
        Directory.CreateDirectory(outDir);
        var md = new StringBuilder();
        md.Append("# UI parity: ").Append(Path.GetFileName(a.TrimEnd('\\'))).Append(" vs ").Append(Path.GetFileName(b.TrimEnd('\\'))).Append("\n\n");
        int fails = 0;
        var report = new StringBuilder();
        var tree = new StringBuilder();
        treeDiffer = 0;

        // dumps (and Tab orders) and replay: text, any difference fails
        foreach (string part in new[] { "dumps", "replay" }) {
            var files = Rel(Path.Combine(a, part)).Union(Rel(Path.Combine(b, part))).OrderBy(x => x, StringComparer.Ordinal).ToList();
            int same = 0, diff = 0;
            foreach (string f in files) {
                string fa = Path.Combine(a, part, f), fb = Path.Combine(b, part, f);
                if (!File.Exists(fa) || !File.Exists(fb)) {
                    ++diff;
                    report.Append("FAIL ").Append(part).Append('/').Append(f).Append(": only in ").Append(File.Exists(fa) ? "before" : "after").Append('\n');
                    continue;
                }
                var la = Functional(part, f, File.ReadAllLines(fa)).ToArray();
                var lb = Functional(part, f, File.ReadAllLines(fb)).ToArray();
                if (part == "replay") TreeChanges(File.ReadAllLines(fa), File.ReadAllLines(fb), tree);
                if (la.SequenceEqual(lb)) { ++same; continue; }
                ++diff;
                report.Append("FAIL ").Append(part).Append('/').Append(f).Append('\n');
                if (la.Length == lb.Length) {
                    // line by line: where each differing line first differs, with what is around it
                    int shown = 0;
                    for (int i = 0; i < la.Length && shown < 8; ++i) {
                        if (la[i] == lb[i]) continue;
                        ++shown;
                        int at = 0;
                        while (at < la[i].Length && at < lb[i].Length && la[i][at] == lb[i][at]) ++at;
                        report.Append("    line ").Append(i + 1).Append('\n');
                        report.Append("    - ").Append(Around(la[i], at)).Append('\n');
                        report.Append("    + ").Append(Around(lb[i], at)).Append('\n');
                    }
                } else {
                    var onlyA = la.Except(lb).Take(8).ToList();
                    var onlyB = lb.Except(la).Take(8).ToList();
                    foreach (string l in onlyA) report.Append("    - ").Append(Trim(l)).Append('\n');
                    foreach (string l in onlyB) report.Append("    + ").Append(Trim(l)).Append('\n');
                    if (onlyA.Count == 0 && onlyB.Count == 0) report.Append("    (same lines, another order)\n");
                }
            }
            fails += diff;
            md.Append("- ").Append(part).Append(": ").Append(files.Count).Append(" files, ").Append(same).Append(" the same, **")
              .Append(diff).Append(" different**\n");
        }
        md.Append("- replay's tree changes (information only: what else shows after an action depends on the screenful): ")
          .Append(treeDiffer).Append(" actions differ, listed in replay-tree.txt\n");
        // geometry: reported, never a failure
        {
            var files = Rel(Path.Combine(a, "geometry")).Intersect(Rel(Path.Combine(b, "geometry"))).ToList();
            int moved = files.Count(f => !File.ReadAllLines(Path.Combine(a, "geometry", f)).SequenceEqual(File.ReadAllLines(Path.Combine(b, "geometry", f))));
            md.Append("- geometry (information only): ").Append(files.Count).Append(" states, ").Append(moved).Append(" with elements moved or resized\n");
        }
        // screenshots
        var shots = Rel(Path.Combine(a, "shots")).Union(Rel(Path.Combine(b, "shots"))).Where(f => f.EndsWith(".png")).OrderBy(x => x, StringComparer.Ordinal).ToList();
        int identical = 0, changed = 0, missing = 0;
        var top = new List<KeyValuePair<double, string>>();
        foreach (string f in shots) {
            string fa = Path.Combine(a, "shots", f), fb = Path.Combine(b, "shots", f);
            if (!File.Exists(fa) || !File.Exists(fb)) {
                ++missing;
                report.Append("SHOT only in ").Append(File.Exists(fa) ? "before" : "after").Append(": ").Append(f).Append('\n');
                continue;
            }
            double share = Pair(fa, fb, Path.Combine(outDir, "shots", f));
            if (share == 0) ++identical;
            else { ++changed; top.Add(new KeyValuePair<double, string>(share, f)); }
        }
        md.Append("- screenshots: ").Append(shots.Count).Append(" pairs, ").Append(identical).Append(" identical, ").Append(changed)
          .Append(" changed (side by side in shots/: before | after | changed pixels in red), ").Append(missing).Append(" without a pair\n\n");
        md.Append(fails == 0 ? "**Functional result: PASS** (0 differences in dumps, Tab orders and replay)\n\n"
                             : "**Functional result: FAIL** (" + fails + " files differ: see report.txt)\n\n");
        if (top.Count > 0) {
            md.Append("Most changed screenshots:\n\n");
            foreach (var kv in top.OrderByDescending(x => x.Key).Take(25))
                md.Append("- ").Append((kv.Key * 100).ToString("0.00")).Append("% ").Append(kv.Value).Append('\n');
            md.Append('\n');
        }
        if (!string.IsNullOrEmpty(kitNote)) md.Append(kitNote).Append('\n');
        Util.Write(Path.Combine(outDir, "summary.md"), md.ToString());
        Util.Write(Path.Combine(outDir, "report.txt"), report.Length == 0 ? "no differences\n" : report.ToString());
        Util.Write(Path.Combine(outDir, "replay-tree.txt"), tree.Length == 0 ? "no differences\n" : tree.ToString());
        return fails;
    }

    // kText_N and kNone_N number the texts showing in a screenful (accessibility.cpp): positional, so left out.
    static readonly Regex TextKey = new Regex("\"key\":\"(kText|kNone)_\\d+\"");
    static readonly Regex TreeField = new Regex(",\"tree\":(\\[.*\\])\\}$");
    static string Unnumbered(string l) { return TextKey.Replace(l, "\"key\":\"$1_#\""); }

    // What a file says about function, apart from where it showed. A dump is read a screenful at a time
    // ({"scrolled":N} between): a layout change moves where each screenful starts, so the same controls fall into other
    // screenfuls, repeat across two, and the texts renumber. Its screenfuls are merged: every line once, in the order
    // first seen, the markers dropped and the text keys unnumbered. Tab orders (dumps\<tag>-tab\*.txt) are compared as
    // they are. A replay step is compared without its tree changes (TreeChanges): page, action, control, argument and
    // the ini files' hashes after it.
    static int treeDiffer;
    static List<string> Functional(string part, string file, string[] lines) {
        if (part == "replay") return lines.Select(l => TreeField.Replace(l, "}")).ToList();
        if (!file.EndsWith(".jsonl", StringComparison.OrdinalIgnoreCase)) return lines.ToList();
        var seen = new HashSet<string>();
        var o = new List<string>();
        foreach (string raw in lines) {
            if (raw.StartsWith("{\"scrolled\":")) continue;
            string l = Unnumbered(raw);
            if (seen.Add(l)) o.Add(l);
        }
        return o;
    }

    // The replay's tree changes step by step (as sets, text keys unnumbered): information only. An action's effect on
    // the settings is the ini hashes, which must match; what else showed after it depends on the screenful.
    static void TreeChanges(string[] a, string[] b, StringBuilder o) {
        for (int i = 0; i < Math.Min(a.Length, b.Length); ++i) {
            Match ma = TreeField.Match(a[i]), mb = TreeField.Match(b[i]);
            var ta = new HashSet<string>(Json.Strings(ma.Success ? ma.Groups[1].Value : "[]").Select(Unnumbered));
            var tb = new HashSet<string>(Json.Strings(mb.Success ? mb.Groups[1].Value : "[]").Select(Unnumbered));
            if (ta.SetEquals(tb)) continue;
            ++treeDiffer;
            o.Append("step ").Append(i).Append(": ").Append(Trim(TreeField.Replace(b[i], "}"))).Append('\n');
            foreach (string l in ta.Except(tb).Take(6)) o.Append("    before ").Append(Trim(l)).Append('\n');
            foreach (string l in tb.Except(ta).Take(6)) o.Append("    after  ").Append(Trim(l)).Append('\n');
        }
    }

    static string Trim(string l) { return l.Length > 300 ? l.Substring(0, 300) + "\u2026" : l; }

    // The start of a line (its step, page, action) and the stretch around `at`, where it first differs.
    static string Around(string l, int at) {
        if (l.Length <= 300) return l;
        int from = Math.Max(0, at - 120);
        string head = l.Substring(0, Math.Min(140, l.Length));
        return from <= 140 ? Trim(l) : head + " \u2026 " + l.Substring(from, Math.Min(260, l.Length - from)) + "\u2026";
    }

    static List<string> Rel(string root) {
        if (!Directory.Exists(root)) return new List<string>();
        int n = root.TrimEnd('\\').Length + 1;
        return Directory.GetFiles(root, "*", SearchOption.AllDirectories).Select(f => f.Substring(n)).ToList();
    }

    // The share of pixels that differ; when any do, before | after | mask written to `outPng`.
    static double Pair(string fa, string fb, string outPng) {
        using (var ia = new Bitmap(fa))
        using (var ib = new Bitmap(fb)) {
            int w = Math.Max(ia.Width, ib.Width), h = Math.Max(ia.Height, ib.Height);
            var ba = Pixels(ia, w, h);
            var bb = Pixels(ib, w, h);
            int differ = 0;
            var mask = new byte[ba.Length];
            for (int i = 0; i < ba.Length; i += 4) {
                bool d = ba[i] != bb[i] || ba[i + 1] != bb[i + 1] || ba[i + 2] != bb[i + 2];
                if (d) { ++differ; mask[i] = 0; mask[i + 1] = 0; mask[i + 2] = 255; }
                else { byte g = (byte)((ba[i] + ba[i + 1] + ba[i + 2]) / 9 + 170); mask[i] = g; mask[i + 1] = g; mask[i + 2] = g; }
                mask[i + 3] = 255;
            }
            if (differ == 0 && ia.Width == ib.Width && ia.Height == ib.Height) return 0;
            using (var side = new Bitmap(w * 3 + 16, h, PixelFormat.Format32bppArgb)) {
                using (var g = Graphics.FromImage(side)) {
                    g.Clear(Color.Magenta);
                    g.DrawImageUnscaled(ia, 0, 0);
                    g.DrawImageUnscaled(ib, w + 8, 0);
                }
                using (var m = new Bitmap(w, h, PixelFormat.Format32bppArgb)) {
                    var d = m.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb);
                    Marshal.Copy(mask, 0, d.Scan0, mask.Length);
                    m.UnlockBits(d);
                    using (var g = Graphics.FromImage(side)) g.DrawImageUnscaled(m, 2 * (w + 8), 0);
                }
                Directory.CreateDirectory(Path.GetDirectoryName(outPng));
                side.Save(outPng, ImageFormat.Png);
            }
            return differ == 0 ? 1e-9 : (double)differ / (w * h);
        }
    }

    static byte[] Pixels(Bitmap b, int w, int h) {
        using (var c = new Bitmap(w, h, PixelFormat.Format32bppArgb)) {
            using (var g = Graphics.FromImage(c)) {
                g.Clear(Color.Magenta);
                g.DrawImageUnscaled(b, 0, 0);
            }
            var d = c.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.ReadOnly, PixelFormat.Format32bppArgb);
            var bytes = new byte[w * h * 4];
            Marshal.Copy(d.Scan0, bytes, 0, bytes.Length);  // stride is w * 4 for 32bpp
            c.UnlockBits(d);
            return bytes;
        }
    }
}

}  // namespace UiParity
