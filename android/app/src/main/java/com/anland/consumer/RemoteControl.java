package com.anland.consumer;

import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ThreadFactory;

/**
 * Minimal client for the private TCP control extension of the remote bridge.
 *
 * <p>See {@code docs/PROTOCOL.md} section 6. The bridge listens on the same port
 * number as its QUIC listener, so the host/port are parsed straight out of the
 * QUIC URL stored in the {@code socket_path} preference:
 * {@code quic://192.168.1.2:8080} connects its TCP control channel to
 * {@code 192.168.1.2:8080}.
 *
 * <p>The wire format is one request line and one response line per connection:
 * <pre>
 * ALR1 &lt;COMMAND&gt; [key=value ...]\n
 * ALR1 OK [key=value ...]\n
 * ALR1 ERR code=&lt;code&gt; msg=&lt;text&gt;\n
 * </pre>
 *
 * <p>This class is pure Java (no JNI). Every network call runs on a private
 * worker thread; result callbacks are delivered on the main looper so callers
 * may touch views directly. Call {@link #shutdown()} when done with an
 * instance. Timeouts are {@link #TIMEOUT_MS} unless a caller asks otherwise.
 */
public final class RemoteControl {
    private static final String TAG = "AnlandRemote";

    /** Default bridge URL used when the preference is empty. */
    public static final String DEFAULT_URL = "quic://192.168.1.2:8080";
    /** Default bridge port (QUIC and TCP share the number). */
    public static final int DEFAULT_PORT = 8080;
    /** Default per-request socket timeout. */
    public static final int TIMEOUT_MS = 2000;

    private static final String TCP_MAGIC = "ALR1";
    private static final String CLIENT_NAME = "anland-android";

    /**
     * Process-wide record of values already pushed to the bridge. The activity
     * that just changed a setting marks it here, so returning to the desktop
     * window does not reconfigure (and restart) the remote encoder a second
     * time for an identical value.
     */
    private static final Map<String, String> sApplied = new HashMap<>();

    /** Receives a parsed response. Always invoked on the main looper. */
    public interface Callback {
        void onResult(Result result);
    }

    /** Parsed response of a single command. */
    public static final class Result {
        /** True for {@code ALR1 OK}. */
        public final boolean ok;
        /** True when a deduplicating setter skipped an identical value. */
        public final boolean skipped;
        /** Bridge error text for {@code ALR1 ERR}, or a transport error. */
        public final String error;
        /** Parsed {@code key=value} pairs (also {@code code} for an ERR line). */
        public final Map<String, String> values;

        private Result(boolean ok, boolean skipped, String error, Map<String, String> values) {
            this.ok = ok;
            this.skipped = skipped;
            this.error = error;
            this.values = values == null
                    ? Collections.<String, String>emptyMap()
                    : Collections.unmodifiableMap(new LinkedHashMap<>(values));
        }

        static Result ok(Map<String, String> values) {
            return new Result(true, false, null, values);
        }

        static Result error(String error) {
            return new Result(false, false, error, null);
        }

        static Result skipped() {
            return new Result(true, true, null, null);
        }

        /** Value for {@code key}, or {@code fallback}. */
        public String get(String key, String fallback) {
            String v = values.get(key);
            return v == null ? fallback : v;
        }

        /** Value for {@code key}, or null. */
        public String get(String key) {
            return values.get(key);
        }

        /** Human-readable single-line summary for a status/result view. */
        public String describe() {
            if (!ok) return error == null ? "error" : error;
            if (values.isEmpty()) return "OK";
            StringBuilder sb = new StringBuilder();
            for (Map.Entry<String, String> e : values.entrySet()) {
                if (sb.length() > 0) sb.append(' ');
                sb.append(e.getKey()).append('=').append(e.getValue());
            }
            return sb.toString();
        }

        @Override
        public String toString() {
            return describe();
        }
    }

    private final String url;
    private final String host;
    private final int port;
    private final boolean valid;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService executor;

    public RemoteControl(String rawUrl) {
        url = normalizeUrl(rawUrl);
        String h = hostOf(url);
        int p = portOf(url);
        host = h;
        port = p;
        valid = h != null && !h.isEmpty() && p > 0 && p < 65536;
        executor = Executors.newSingleThreadExecutor(new ThreadFactory() {
            @Override
            public Thread newThread(Runnable r) {
                Thread t = new Thread(r, "anland-remote-tcp");
                t.setDaemon(true);
                return t;
            }
        });
        if (!valid)
            Log.w(TAG, "unusable bridge URL: " + url);
    }

    /** The normalised URL this client talks to. Never null. */
    public String url() {
        return url;
    }

    public String host() {
        return host;
    }

    public int port() {
        return port;
    }

    public boolean isValid() {
        return valid;
    }

    /** Release the worker thread. In-flight requests finish first. */
    public void shutdown() {
        executor.shutdown();
    }

    // ------------------------------------------------------------------
    // Commands
    // ------------------------------------------------------------------

    /** {@code HELLO client=anland-android}: liveness/version check. */
    public void hello(Callback cb) {
        submit("HELLO client=" + CLIENT_NAME, TIMEOUT_MS, cb);
    }

    /** {@code STATUS}: geometry / codec / counters. */
    public void status(Callback cb) {
        status(TIMEOUT_MS, cb);
    }

    public void status(int timeoutMs, Callback cb) {
        submit("STATUS", timeoutMs, cb);
    }

    /** {@code SET <key>=<value>}: reconfigure the remote encode pipeline. */
    public void set(String key, String value) {
        set(key, value, null);
    }

    public void set(String key, String value, Callback cb) {
        submit("SET " + safeKey(key) + "=" + safeValue(value), TIMEOUT_MS, cb);
    }

    /**
     * Like {@link #set(String, String, Callback)} but skips the request when the
     * exact value was already applied in this process. Useful on activity
     * resume, where sending a duplicate {@code SET} would restart the remote
     * encoder for nothing.
     */
    public void setIfChanged(final String key, final String value, Callback cb) {
        if (isApplied(key, value)) {
            if (cb != null) cb.onResult(Result.skipped());
            return;
        }
        set(key, value, result -> {
            if (result.ok) markApplied(key, value);
            if (cb != null) cb.onResult(result);
        });
    }

    /** {@code KEYFRAME}: force an IDR on the next frame. */
    public void requestKeyframe() {
        requestKeyframe(null);
    }

    public void requestKeyframe(Callback cb) {
        submit("KEYFRAME", TIMEOUT_MS, cb);
    }

    /** {@code TEST hdr=0|1}: switch the remote source to its test pattern. */
    public void testHdr(boolean hdr) {
        testHdr(hdr, null);
    }

    public void testHdr(boolean hdr, Callback cb) {
        submit("TEST hdr=" + (hdr ? "1" : "0"), TIMEOUT_MS, cb);
    }

    /** {@code SET foreground=off|focused|session [stops=a,b]}. */
    public void setForeground(String mode, String stops) {
        setForeground(mode, stops, null);
    }

    public void setForeground(String mode, String stops, Callback cb) {
        submit(foregroundCommand(mode, stops), TIMEOUT_MS, cb);
    }

    /**
     * Send the bridge foreground policy only if it is not already the applied
     * value in this process (see {@link #setIfChanged}).
     */
    public void setForegroundIfChanged(String mode, String stops, Callback cb) {
        String policy = foregroundPolicy(mode, stops);
        if (isApplied("foreground", policy)) {
            if (cb != null) cb.onResult(Result.skipped());
            return;
        }
        setForeground(mode, stops, result -> {
            if (result.ok) markApplied("foreground", policy);
            if (cb != null) cb.onResult(result);
        });
    }

    /** {@code PING}: returns {@code pong=1}. */
    public void ping() {
        ping(null);
    }

    public void ping(Callback cb) {
        submit("PING", TIMEOUT_MS, cb);
    }

    // ------------------------------------------------------------------
    // Helpers shared with the UI
    // ------------------------------------------------------------------

    /** Builds the {@code SET foreground=... stops=...} request line body. */
    public static String foregroundCommand(String mode, String stops) {
        String m = mode == null || mode.trim().isEmpty() ? "off" : mode.trim();
        String s = stops == null ? "" : stops.trim();
        return "SET foreground=" + m + (s.isEmpty() ? "" : " stops=" + s);
    }

    /** Identity string for the deduplicating foreground setter. */
    public static String foregroundPolicy(String mode, String stops) {
        String m = mode == null || mode.trim().isEmpty() ? "off" : mode.trim();
        String s = stops == null ? "" : stops.trim();
        return m + "|" + s;
    }

    /** Maps the stored preference pair to one of off/focused/session. */
    public static String foregroundMode(boolean enabled, int storedMode) {
        if (!enabled) return "off";
        return storedMode == 2 ? "session" : "focused";
    }

    /**
     * The value of the bridge's {@code resolution} setting: {@code auto} for
     * 0/0, otherwise {@code WxH}.
     */
    public static String resolutionSpec(int width, int height) {
        if (width <= 0 || height <= 0) return "auto";
        return width + "x" + height;
    }

    // ------------------------------------------------------------------
    // Process-wide "already applied" bookkeeping
    // ------------------------------------------------------------------

    public static boolean isApplied(String key, String value) {
        if (key == null || value == null) return false;
        synchronized (sApplied) {
            return value.equals(sApplied.get(key));
        }
    }

    public static void markApplied(String key, String value) {
        if (key == null || value == null) return;
        synchronized (sApplied) {
            sApplied.put(key, value);
        }
    }

    /** Forget what was applied (e.g. after a transport fallback/bridge restart). */
    public static void forgetApplied() {
        synchronized (sApplied) {
            sApplied.clear();
        }
    }

    // ------------------------------------------------------------------
    // URL parsing
    // ------------------------------------------------------------------

    /** Trims and normalises a bridge URL; empty/null becomes {@link #DEFAULT_URL}. */
    public static String normalizeUrl(String raw) {
        if (raw == null) return DEFAULT_URL;
        String s = raw.trim();
        if (s.isEmpty()) return DEFAULT_URL;
        int scheme = s.indexOf("://");
        if (scheme >= 0) {
            // Keep the user's scheme (usually "quic"); only strip surrounding
            // whitespace and a trailing slash that would confuse host parsing.
            s = s.substring(0, scheme + 3) + s.substring(scheme + 3).trim();
            while (s.endsWith("/")) s = s.substring(0, s.length() - 1);
            return s;
        }
        return "quic://" + s;
    }

    /** Host part of a bridge URL, or null when it cannot be parsed. */
    public static String hostOf(String raw) {
        String s = normalizeUrl(raw);
        int scheme = s.indexOf("://");
        String rest = scheme >= 0 ? s.substring(scheme + 3) : s;
        int slash = rest.indexOf('/');
        if (slash >= 0) rest = rest.substring(0, slash);
        if (rest.startsWith("[")) {
            int close = rest.indexOf(']');
            if (close < 0) return null;
            return rest.substring(1, close);
        }
        int colon = rest.lastIndexOf(':');
        if (colon >= 0) {
            String maybePort = rest.substring(colon + 1);
            if (isNumeric(maybePort)) rest = rest.substring(0, colon);
        }
        return rest.isEmpty() ? null : rest;
    }

    /** Port part of a bridge URL; {@link #DEFAULT_PORT} when not specified. */
    public static int portOf(String raw) {
        String s = normalizeUrl(raw);
        int scheme = s.indexOf("://");
        String rest = scheme >= 0 ? s.substring(scheme + 3) : s;
        int slash = rest.indexOf('/');
        if (slash >= 0) rest = rest.substring(0, slash);
        if (rest.startsWith("[")) {
            int close = rest.indexOf(']');
            if (close < 0) return -1;
            rest = rest.substring(close + 1);
            if (rest.startsWith(":")) rest = rest.substring(1);
            return isNumeric(rest) ? clampPort(rest) : DEFAULT_PORT;
        }
        int colon = rest.lastIndexOf(':');
        if (colon < 0) return DEFAULT_PORT;
        return isNumeric(rest.substring(colon + 1))
                ? clampPort(rest.substring(colon + 1)) : -1;
    }

    /** True when the URL has a usable host and port. */
    public static boolean isValidUrl(String raw) {
        String host = hostOf(raw);
        int port = portOf(raw);
        return host != null && !host.isEmpty() && port > 0 && port < 65536;
    }

    // ------------------------------------------------------------------
    // Transport / parsing
    // ------------------------------------------------------------------

    private void submit(final String command, final int timeoutMs, final Callback cb) {
        if (!valid) {
            final Result result = Result.error("Invalid bridge URL: " + url);
            if (cb != null) mainHandler.post(() -> cb.onResult(result));
            else Log.w(TAG, result.error);
            return;
        }
        try {
            executor.execute(() -> {
                final Result result = execute(command, timeoutMs);
                if (result.ok) {
                    Log.d(TAG, command + " -> " + result.describe());
                } else {
                    Log.w(TAG, command + " -> " + result.describe());
                }
                if (cb != null) mainHandler.post(() -> cb.onResult(result));
            });
        } catch (RejectedExecutionException e) {
            final Result result = Result.error("RemoteControl is shut down");
            if (cb != null) mainHandler.post(() -> cb.onResult(result));
        }
    }

    private Result execute(String command, int timeoutMs) {
        final int timeout = timeoutMs > 0 ? timeoutMs : TIMEOUT_MS;
        Socket socket = new Socket();
        try {
            socket.connect(new InetSocketAddress(host, port), timeout);
            socket.setSoTimeout(timeout);
            OutputStream out = socket.getOutputStream();
            out.write((TCP_MAGIC + " " + command + "\n").getBytes(StandardCharsets.UTF_8));
            out.flush();
            BufferedReader in = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            String line = in.readLine();
            if (line == null)
                return Result.error("Bridge closed the control connection without a response");
            return parseResponse(line);
        } catch (Exception e) {
            String message = e.getMessage();
            if (message == null || message.trim().isEmpty())
                message = e.getClass().getSimpleName();
            return Result.error(message);
        } finally {
            try {
                socket.close();
            } catch (Exception ignored) {
                // Best effort.
            }
        }
    }

    /**
     * Parses {@code ALR1 OK ...} / {@code ALR1 ERR ...}. The {@code msg=} value
     * runs to the end of the line, so error text may contain spaces.
     */
    static Result parseResponse(String line) {
        String s = line == null ? "" : line.trim();
        if (!s.startsWith(TCP_MAGIC))
            return Result.error("Unexpected bridge response: " + s);
        String rest = s.substring(TCP_MAGIC.length()).trim();
        boolean ok;
        if (rest.startsWith("OK")) {
            ok = true;
            rest = rest.substring(2).trim();
        } else if (rest.startsWith("ERR")) {
            ok = false;
            rest = rest.substring(3).trim();
        } else {
            return Result.error("Unexpected bridge response: " + s);
        }

        LinkedHashMap<String, String> values = new LinkedHashMap<>();
        String msg = null;
        int i = 0;
        while (i < rest.length()) {
            while (i < rest.length() && Character.isWhitespace(rest.charAt(i))) i++;
            int start = i;
            while (i < rest.length() && !Character.isWhitespace(rest.charAt(i))) i++;
            if (start >= i) break;
            String token = rest.substring(start, i);
            int eq = token.indexOf('=');
            if (eq <= 0) {
                // Not a key=value token; keep it so the error text is not lost.
                if (msg == null) msg = token;
                else msg = msg + " " + token;
                continue;
            }
            String key = token.substring(0, eq);
            String value;
            if (key.equals("msg")) {
                // msg runs to end of line; re-read from after "msg=".
                value = rest.substring(start + eq + 1);
                i = rest.length();
            } else {
                value = token.substring(eq + 1);
            }
            values.put(key, value);
            if (key.equals("msg")) msg = value;
        }
        if (!ok) {
            if (msg == null) msg = "Bridge rejected the request";
            return Result.error(msg + (values.containsKey("code")
                    ? " (code " + values.get("code") + ")" : ""));
        }
        return Result.ok(values);
    }

    private static String safeKey(String key) {
        return key == null ? "" : key.replaceAll("[^A-Za-z0-9_.-]", "");
    }

    private static String safeValue(String value) {
        if (value == null) return "";
        return value.replace('\n', ' ').replace('\r', ' ').trim();
    }

    private static boolean isNumeric(String s) {
        if (s == null || s.isEmpty()) return false;
        for (int i = 0; i < s.length(); i++) {
            if (!Character.isDigit(s.charAt(i))) return false;
        }
        return true;
    }

    private static int clampPort(String s) {
        try {
            int p = Integer.parseInt(s);
            return p > 0 && p < 65536 ? p : -1;
        } catch (NumberFormatException e) {
            return -1;
        }
    }
}
