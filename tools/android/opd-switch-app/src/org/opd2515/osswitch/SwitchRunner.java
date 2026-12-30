// SPDX-License-Identifier: BSD-2-Clause-Patent
// App-private script staging & bounded root execution bridge for opd_switch_core.sh.

package org.opd2515.osswitch;

import android.content.Context;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;

final class SwitchRunner {
    private static final String ASSET_NAME = "opd_switch_core.sh";
    private static final int MAX_CAPTURE_BYTES = 64 * 1024;
    private static final int MAX_ASSET_BYTES = 256 * 1024;
    private static final long DEFAULT_TIMEOUT_SEC = 30L;
    private static final Object SCRIPT_LOCK = new Object();
    // Per process, not per Activity. The shell's flock still arbitrates other clients.
    private static final AtomicBoolean WRITING = new AtomicBoolean();
    private static volatile boolean rebootPending;

    static boolean writePending() {
        return WRITING.get() || rebootPending;
    }

    static String pendingMessage() {
        return rebootPending ? "系统已接受重启请求，请等待启动完成。"
                : "上一项操作仍可能生效，请等待授权或操作结束后刷新，勿重复提交。";
    }

    private static void finishWrite(int exitCode, boolean reboot) {
        if (reboot && exitCode == 0) rebootPending = true;
        WRITING.set(false);
    }

    private static void releaseAfterExit(Process writer, boolean reboot) {
        if (!writer.isAlive()) {
            finishWrite(writer.exitValue(), reboot);
            return;
        }
        // A timeout only bounds the UI wait. su may still be awaiting authorization.
        Thread watcher = new Thread(() -> {
            for (;;) {
                try {
                    finishWrite(writer.waitFor(), reboot);
                    return;
                } catch (InterruptedException ignored) {
                    // An interruption is not evidence of process exit.
                }
            }
        }, "opd-sw-writer-exit");
        watcher.setDaemon(true);
        watcher.start();
    }

    static final class ExecResult {
        final int exitCode;
        final String stdout;
        final String stderr;
        final boolean timedOut;

        ExecResult(int exitCode, String stdout, String stderr, boolean timedOut) {
            this.exitCode = exitCode;
            this.stdout = stdout;
            this.stderr = stderr;
            this.timedOut = timedOut;
        }
    }

    private final Context appContext;

    SwitchRunner(Context context) {
        this.appContext = context.getApplicationContext();
    }

    private String ensureCoreScript() throws IOException {
        synchronized (SCRIPT_LOCK) {
            File dir = appContext.getFilesDir();
            File target = new File(dir, ASSET_NAME);
            byte[] assetBytes;
            try (InputStream in = appContext.getAssets().open(ASSET_NAME)) {
                assetBytes = readAssetStrict(in, MAX_ASSET_BYTES);
            }

            boolean needsWrite = !target.isFile() || target.length() != assetBytes.length;
            if (!needsWrite) {
                try (InputStream existing = new FileInputStream(target)) {
                    byte[] cur = readAssetStrict(existing, MAX_ASSET_BYTES);
                    needsWrite = !Arrays.equals(cur, assetBytes);
                } catch (IOException ignored) {
                    needsWrite = true;
                }
            }

            if (needsWrite) {
                File tmp = File.createTempFile("opd_switch_core.", ".tmp", dir);
                boolean installed = false;
                try {
                    try (FileOutputStream out = new FileOutputStream(tmp)) {
                        out.write(assetBytes);
                        out.getFD().sync();
                    }
                    // Owner-only 0700 in app-private dir; UID 0 (su) reads it directly without world-write risk.
                    tmp.setReadable(false, false);
                    tmp.setWritable(false, false);
                    tmp.setExecutable(false, false);
                    tmp.setReadable(true, true);
                    tmp.setWritable(true, true);
                    tmp.setExecutable(true, true);
                    if (!tmp.renameTo(target)) {
                        throw new IOException("Failed to atomically install " + target.getAbsolutePath());
                    }
                    installed = true;
                } finally {
                    if (!installed) {
                        tmp.delete();
                    }
                }
            } else {
                target.setReadable(true, true);
                target.setExecutable(true, true);
            }
            return target.getCanonicalPath();
        }
    }

    ExecResult run(String... args) {
        boolean readOnly = args.length > 0 && "status".equals(args[0]);
        boolean reboot = args.length == 1 && ("to-macos".equals(args[0]) || "to-gbl".equals(args[0]));
        if (!readOnly && !WRITING.compareAndSet(false, true)) {
            return new ExecResult(75, "", pendingMessage(), false);
        }
        Process proc = null;
        try {
            if (!readOnly && rebootPending) return new ExecResult(75, "", pendingMessage(), false);
            String suCmd;
            try {
                suCmd = OpdSwitchCore.buildSuCommand(ensureCoreScript(), args);
            } catch (IOException e) {
                return new ExecResult(-1, "", "Failed to extract core script: " + e.getMessage(), false);
            } catch (IllegalArgumentException e) {
                return new ExecResult(-2, "", "Blocked invalid command: " + e.getMessage(), false);
            }
            ProcessBuilder pb = new ProcessBuilder("su", "-c", suCmd);
            proc = pb.start();
            try {
                proc.getOutputStream().close();
            } catch (IOException ignored) {}

            final InputStream outStream = proc.getInputStream();
            final InputStream errStream = proc.getErrorStream();
            final ByteArrayOutputStream outBuf = new ByteArrayOutputStream();
            final ByteArrayOutputStream errBuf = new ByteArrayOutputStream();

            Thread tOut = new Thread(() -> drainBounded(outStream, outBuf), "opd-sw-out");
            Thread tErr = new Thread(() -> drainBounded(errStream, errBuf), "opd-sw-err");
            tOut.setDaemon(true);
            tErr.setDaemon(true);
            tOut.start();
            tErr.start();

            boolean finished = proc.waitFor(DEFAULT_TIMEOUT_SEC, TimeUnit.SECONDS);
            if (!finished && !readOnly) {
                // Continue draining the output. A live writer retains the kernel guard.
                return new ExecResult(124, "", "等待超时，结果未确认。" + pendingMessage(), true);
            }
            if (!finished) {
                proc.destroyForcibly();
            }
            tOut.join(1000L);
            tErr.join(1000L);

            int rc = finished ? proc.exitValue() : 124;
            return new ExecResult(
                    rc,
                    new String(outBuf.toByteArray(), StandardCharsets.UTF_8),
                    new String(errBuf.toByteArray(), StandardCharsets.UTF_8),
                    !finished
            );
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            if (readOnly && proc != null) proc.destroyForcibly();
            return new ExecResult(-3, "", readOnly ? "体检已中断。" : "等待已中断，结果未确认。" + pendingMessage(), false);
        } catch (IOException e) {
            return new ExecResult(127, "", "su execution failed: " + e.getMessage(), false);
        } finally {
            if (readOnly) {
                if (proc != null) proc.destroy();
            } else if (proc == null) {
                WRITING.set(false);
            } else {
                releaseAfterExit(proc, reboot);
            }
        }
    }

    private static byte[] readAssetStrict(InputStream in, int maxBytes) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[4096];
        int n;
        int total = 0;
        while ((n = in.read(buf)) >= 0) {
            if (total + n > maxBytes) {
                throw new IOException("asset exceeds maximum allowed size (" + maxBytes + " bytes)");
            }
            out.write(buf, 0, n);
            total += n;
        }
        return out.toByteArray();
    }

    private static void drainBounded(InputStream in, ByteArrayOutputStream out) {
        byte[] buf = new byte[2048];
        int total = 0;
        try {
            int n;
            while ((n = in.read(buf)) >= 0) {
                int keep = Math.min(n, MAX_CAPTURE_BYTES - total);
                if (keep > 0) {
                    out.write(buf, 0, keep);
                    total += keep;
                }
            }
        } catch (IOException ignored) {
        } finally {
            try {
                in.close();
            } catch (IOException ignored) {}
        }
    }
}
