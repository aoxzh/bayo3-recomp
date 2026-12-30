package io.github.bayonetta3recomp;

import android.app.Activity;
import android.app.GameManager;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.view.InputDevice;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.io.Writer;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.regex.Pattern;

// The bug report, from the launcher's Report a bug / Share a bug report and from the in-game menu (GameActivity):
// one plain-text .txt file holding chip-and-app.txt, config.txt and the end of nx.log (plus setup.log when relevant) —
// never a .zip archive and never game files. With `issue`, the .txt report is saved to Downloads and our GitHub issue
// page opens pre-filled with a ~2 KB diagnostic digest (device, active settings, warnings/errors/crash lines and log
// tail) so most reports can be triaged right from the issue text even when the player attaches nothing.
final class Report {
    private static final long MAX_LOG_BYTES = 4L << 20;
    private static final long MAX_SETUP_LOG_BYTES = 1L << 20;
    private static final long MAX_CONFIG_BYTES = 64L << 10;
    private static final long DIGEST_SCAN_BYTES = 256L << 10;
    private static final int MAX_DIGEST_CHARS = 2100;
    private static final int MAX_URL_LEN = 6500;

    private static final Pattern SD_UUID = Pattern.compile("/storage/[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}(?=/|$)");
    private static final Pattern HIGHLIGHT = Pattern.compile(
            "(?i)(^CRASH:|fatal|SIGSEGV|SIGABRT|SIGBUS|SIGILL|\\bhost (?:pc|lr|#\\d)|\\bguest lr\\b|"
                    + "\\berror\\b|\\bfailed\\b|mismatch|VkResult|0xc00d|\\bwarning\\b|not decodable|unavailable|"
                    + "^movie\\(android\\): (?:output|warning|.*failed)|nvn/vk: (?:GPU \\d|using GPU|extensions missing)|"
                    + "sanitized)");

    private Report() {}

    // The GPU name: ChipInfo.gpu() makes an EGL context, which the launcher does once and keeps here, so the game's
    // process (GameActivity, Vulkan in use) never has to.
    private static File gpuFile(Context c) { return new File(c.getFilesDir(), "gpu.txt"); }

    static void keepGpu(Context c, String gpu) {
        if (gpu == null) return;
        try (Writer w = new OutputStreamWriter(new FileOutputStream(gpuFile(c)), StandardCharsets.UTF_8)) {
            w.write(gpu + "\n");
        } catch (IOException ignored) {
        }
    }

    static String keptGpu(Context c) {
        try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(gpuFile(c)),
                StandardCharsets.UTF_8))) {
            String s = r.readLine();
            return s == null || s.trim().isEmpty() ? null : s.trim();
        } catch (IOException e) {
            return null;
        }
    }

    static String appVersion(Context c) {
        try {
            PackageInfo pi = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            return pi.versionName;
        } catch (Exception e) {
            return "?";
        }
    }

    static String gameMode(Context c) {
        if (Build.VERSION.SDK_INT < 31) return null;
        GameManager gm = c.getSystemService(GameManager.class);
        if (gm == null) return null;
        switch (gm.getGameMode()) {
            case GameManager.GAME_MODE_STANDARD: return "Standard";
            case GameManager.GAME_MODE_PERFORMANCE: return "Performance";
            case GameManager.GAME_MODE_BATTERY: return "Battery";
            case 4: return "Custom";
            default: return null;
        }
    }

    // The connected controllers by name. A controller number is what the system gives real pads (built-in ones too);
    // vendor virtual devices that report joystick classes (force-feedback nodes and the like) have none.
    static List<String> pads() {
        List<String> names = new ArrayList<>();
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual() || d.getControllerNumber() <= 0) continue;
            int s = d.getSources();
            if ((s & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                    || (s & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
                if (!names.contains(d.getName())) names.add(d.getName());
        }
        return names;
    }

    static String sanitizeText(String raw) {
        if (raw == null || raw.isEmpty()) return "";
        String norm = SD_UUID.matcher(raw).replaceAll("/storage/<SD_CARD>");
        StringBuilder sb = new StringBuilder(norm.length());
        for (int i = 0; i < norm.length(); i++) {
            char ch = norm.charAt(i);
            if (ch == '\r') {
                if (i + 1 >= norm.length() || norm.charAt(i + 1) != '\n') sb.append('\n');
            } else if (ch == '\n' || ch == '\t' || (ch >= 0x20 && ch != 0x7f)) {
                sb.append(ch);
            }
        }
        return sb.toString();
    }

    // chip-and-app.txt. `from`: "launcher" or "in-game"; `controllers` as the launcher shows them.
    static String text(Context c, String from, String gpu, DataCheck data, Config cfg, String controllers) {
        StringBuilder b = new StringBuilder();
        String version = "?";
        try {
            PackageInfo pi = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            version = pi.versionName + " (" + pi.getLongVersionCode() + ")";
        } catch (Exception ignored) {
        }
        b.append("Bayonetta 3 Recomp: ").append(from).append(" report, ")
                .append(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss Z", Locale.US).format(new Date())).append('\n');
        b.append("app: ").append(version).append('\n');
        b.append("android: ").append(Build.VERSION.RELEASE).append(" (API ").append(Build.VERSION.SDK_INT).append(")\n");
        b.append("soc: ").append(ChipInfo.soc()).append('\n');
        b.append("gpu: ").append(gpu == null ? "?" : gpu).append('\n');
        b.append("abi: ").append(Build.SUPPORTED_ABIS.length > 0 ? Build.SUPPORTED_ABIS[0] : "?").append('\n');
        b.append("cpus: ").append(Runtime.getRuntime().availableProcessors()).append('\n');
        PowerManager pm = c.getSystemService(PowerManager.class);
        b.append("thermal status: ").append(pm == null ? -1 : pm.getCurrentThermalStatus()).append('\n');
        String mode = gameMode(c);
        b.append("game mode: ").append(mode == null ? "unsupported" : mode).append('\n');
        b.append("all-files access: ").append(Environment.isExternalStorageManager()).append('\n');
        if (data != null) {
            String folderKind = data.root != null && SD_UUID.matcher(data.root.getPath()).find()
                    ? "<SD_CARD>" : "<INTERNAL>";
            b.append("data folder: ").append(folderKind).append(data.ready() ? " (ready)" : " (incomplete)").append('\n');
            for (DataCheck.Item i : data.missing) b.append("  missing: ").append(i.path).append('\n');
            b.append("pipeline cache: ").append(data.cacheFiles).append(" file(s), ")
                    .append(DataCheck.size(data.cacheBytes)).append('\n');
        }
        if (cfg != null) b.append("profile: ").append(cfg.profile()).append('\n');
        b.append("controllers: ").append(controllers).append('\n');
        return sanitizeText(b.toString());
    }

    private static String clipLine(String s, int limit) {
        String t = s.trim();
        return t.length() <= limit ? t : t.substring(0, limit - 1) + "…";
    }

    private static String readTailText(File f, long maxBytes) throws IOException {
        if (f == null || !f.isFile()) return "";
        long len = f.length();
        long skip = Math.max(0, len - maxBytes);
        ByteArrayOutputStream out = new ByteArrayOutputStream((int) Math.min(len - skip, 1L << 20));
        try (FileInputStream in = new FileInputStream(f)) {
            long rem = skip;
            while (rem > 0) {
                long s = in.skip(rem);
                if (s <= 0) break;
                rem -= s;
            }
            byte[] buf = new byte[1 << 15];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        }
        byte[] raw = out.toByteArray();
        int off = 0;
        if (skip > 0) {
            for (int i = 0; i < Math.min(raw.length, 256); i++) {
                if (raw[i] == '\n') {
                    off = i + 1;
                    skip += off;
                    break;
                }
            }
        }
        String body = sanitizeText(new String(raw, off, raw.length - off, StandardCharsets.UTF_8));
        if (!body.isEmpty() && !body.endsWith("\n")) body += "\n";
        return (skip > 0 ? "[... the first " + skip + " bytes are cut ...]\n" : "") + body;
    }

    private static String buildDigest(Activity a, String chipText, File root, String gpu) {
        List<String> lines = new ArrayList<>();
        lines.add("app: " + appVersion(a));
        lines.add("android: " + Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + ")");
        lines.add("chip: " + ChipInfo.soc());
        lines.add("GPU: " + (gpu == null ? "?" : gpu));
        for (String ln : chipText.split("\n")) {
            if (ln.startsWith("thermal status: ") || ln.startsWith("game mode: ") || ln.startsWith("profile: ")
                    || ln.startsWith("data folder: ") || ln.startsWith("  missing: ")
                    || ln.startsWith("pipeline cache: ")) {
                lines.add(clipLine(ln, 120));
            }
        }
        if (root != null) {
            try {
                String cfgText = readTailText(new File(root, "config.txt"), MAX_CONFIG_BYTES);
                List<String> kvs = new ArrayList<>();
                for (String ln : cfgText.split("\n")) {
                    String t = ln.trim();
                    if (!t.isEmpty() && !t.startsWith("#") && !t.startsWith("[... ")) kvs.add(clipLine(t, 64));
                }
                if (!kvs.isEmpty()) {
                    lines.add("settings: " + String.join(", ", kvs.subList(0, Math.min(kvs.size(), 12))));
                }
            } catch (IOException ignored) {
            }

            File nxLog = new File(root, "nx.log");
            File setupLog = new File(root, "setup.log");
            File primary = nxLog.isFile() ? nxLog : (setupLog.isFile() ? setupLog : null);
            if (primary != null) {
                try {
                    String tail = readTailText(primary, DIGEST_SCAN_BYTES);
                    List<String> all = new ArrayList<>();
                    LinkedHashSet<String> highlights = new LinkedHashSet<>();
                    for (String ln : tail.split("\n")) {
                        String t = ln.trim();
                        if (t.isEmpty() || t.startsWith("[... the first ")) continue;
                        all.add(t);
                        if (HIGHLIGHT.matcher(t).find()) highlights.add(clipLine(t, 180));
                    }
                    if (!highlights.isEmpty()) {
                        lines.add("--- highlights (" + primary.getName() + ") ---");
                        List<String> hl = new ArrayList<>(highlights);
                        if (hl.size() <= 10) {
                            lines.addAll(hl);
                        } else {
                            lines.addAll(hl.subList(0, 3));
                            lines.addAll(hl.subList(hl.size() - 7, hl.size()));
                        }
                    }
                    if (!all.isEmpty()) {
                        lines.add("--- tail (" + primary.getName() + ") ---");
                        int from = Math.max(0, all.size() - 10);
                        for (int i = from; i < all.size(); i++) lines.add(clipLine(all.get(i), 160));
                    }
                } catch (IOException ignored) {
                }
            }
        }
        StringBuilder out = new StringBuilder();
        for (String ln : lines) {
            int need = ln.length() + (out.length() > 0 ? 1 : 0);
            if (out.length() + need > MAX_DIGEST_CHARS) {
                if (out.length() > 0) out.append('\n');
                out.append("[... digest truncated ...]");
                break;
            }
            if (out.length() > 0) out.append('\n');
            out.append(ln);
        }
        return out.toString();
    }

    private static Uri buildIssueUri(String reportName, String digest) {
        String reportNote = "Optional: attach " + reportName + " from your phone's Downloads folder if full logs are "
                + "needed (plain .txt with logs and settings, no game files — please do not upload .zip archives).";
        String[] rawLines = digest.split("\n");
        List<String> kept = new ArrayList<>();
        for (String s : rawLines) kept.add(s);
        while (true) {
            Uri uri = Uri.parse("https://github.com/aoxzh/bayo3-recomp/issues/new").buildUpon()
                    .appendQueryParameter("template", "bug.yml")
                    .appendQueryParameter("title", "[Bug][Android] ")
                    .appendQueryParameter("report", reportNote)
                    .appendQueryParameter("device", String.join("\n", kept)).build();
            if (uri.toString().length() <= MAX_URL_LEN || kept.size() <= 4) return uri;
            if ("[... digest truncated ...]".equals(kept.get(kept.size() - 1))) kept.remove(kept.size() - 1);
            if (kept.size() > 4) kept.remove(kept.size() - 1);
            kept.add("[... digest truncated ...]");
        }
    }

    private static void openIssue(Activity a, String reportName, String digest) {
        Uri uri = buildIssueUri(reportName, digest);
        try {
            a.startActivity(new Intent(Intent.ACTION_VIEW, uri));
        } catch (Exception e) {
            Toast.makeText(a, Tr.t("No browser found: open github.com/aoxzh/bayo3-recomp/issues"), Toast.LENGTH_LONG).show();
        }
    }

    // Makes the plain-text .txt report on its own thread, then opens the pre-filled issue page or the share sheet.
    static void make(final Activity a, final String text, final File root, final boolean issue, final String gpu) {
        final Handler ui = new Handler(Looper.getMainLooper());
        Toast.makeText(a, Tr.t("Preparing the report…"), Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            File dir = SupportProvider.dir(a);
            File[] old = dir.listFiles();
            if (old != null) for (File f : old) f.delete();
            dir.mkdirs();
            String stamp = new SimpleDateFormat("yyyyMMdd-HHmm", Locale.US).format(new Date());
            File reportFile = new File(dir, "bayonetta3-report-" + stamp + ".txt");
            String cleanHeader = sanitizeText(text);
            String error = null;
            try (Writer w = new OutputStreamWriter(new FileOutputStream(reportFile), StandardCharsets.UTF_8)) {
                w.write("========================================================================\n");
                w.write("Bayonetta 3 Recomp bug report (plain text, no game files)\n");
                w.write("========================================================================\n");
                w.write("===== [chip-and-app.txt] =====\n");
                w.write(cleanHeader);
                if (!cleanHeader.endsWith("\n")) w.write("\n");
                if (root != null) {
                    writeSection(w, "config.txt", new File(root, "config.txt"), MAX_CONFIG_BYTES);
                    File nxLog = new File(root, "nx.log");
                    writeSection(w, "nx.log", nxLog, MAX_LOG_BYTES);
                    File setupLog = new File(root, "setup.log");
                    if (setupLog.isFile() && (!nxLog.isFile() || setupLog.lastModified() >= nxLog.lastModified())) {
                        writeSection(w, "setup.log", setupLog, MAX_SETUP_LOG_BYTES);
                    }
                }
            } catch (IOException e) {
                error = e.getMessage();
            }
            final String digest = issue && error == null ? buildDigest(a, cleanHeader, root, gpu) : "";
            File saved = null;
            if (issue && error == null) {
                File downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
                File copy = new File(downloads, reportFile.getName());
                try (FileInputStream in = new FileInputStream(reportFile);
                     FileOutputStream out = new FileOutputStream(copy)) {
                    byte[] buf = new byte[1 << 16];
                    for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
                    saved = copy;
                } catch (IOException ignored) {  // no access to Downloads: the share sheet below
                }
            }
            final String err = error;
            final File inDownloads = saved;
            ui.post(() -> {
                if (err != null) {
                    Toast.makeText(a, Tr.f("Could not make the report: %s", err), Toast.LENGTH_LONG).show();
                    return;
                }
                if (inDownloads != null) {
                    Toast.makeText(a, Tr.f("Saved %s in Downloads: attach it on the page that opens",
                            inDownloads.getName()), Toast.LENGTH_LONG).show();
                    openIssue(a, inDownloads.getName(), digest);
                    return;
                }
                Uri uri = SupportProvider.uri(a, reportFile);
                Intent send = new Intent(Intent.ACTION_SEND);
                send.setType("text/plain");
                send.putExtra(Intent.EXTRA_STREAM, uri);
                send.putExtra(Intent.EXTRA_SUBJECT, "Bayonetta 3 Recomp bug report");
                send.putExtra(Intent.EXTRA_TEXT, "What happened, and what you were doing:\n\n");
                send.setClipData(ClipData.newRawUri(reportFile.getName(), uri));
                send.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                a.startActivity(Intent.createChooser(send, Tr.t("Send the bug report")));
            });
        }, "report").start();
    }

    private static void writeSection(Writer w, String title, File f, long maxBytes) throws IOException {
        if (f == null || !f.isFile()) return;
        w.write("\n===== [" + title + "] =====\n");
        w.write(readTailText(f, maxBytes));
    }
}
