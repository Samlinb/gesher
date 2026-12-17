/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/** Real admission/cancellation/copy ownership; provider and Windows waits are fixtures. */
public final class WindowsShareWorkTest {
    private static int checks;
    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
        ++checks;
    }
    private static void waitFor(CountDownLatch latch) {
        boolean interrupted = false;
        for (;;) {
            try { latch.await(); break; }
            catch (InterruptedException ignored) { interrupted = true; }
        }
        if (interrupted) Thread.currentThread().interrupt();
    }
    private static void await(CountDownLatch latch, String message) throws Exception {
        check(latch.await(3, TimeUnit.SECONDS), message);
    }
    private static void fails(WindowsShareWork work, WindowsShareWork.Work action) throws Exception {
        try { work.execute(() -> true, action); }
        catch (IOException expected) { ++checks; return; }
        throw new AssertionError("Expected refusal");
    }
    private static void busy(WindowsShareWork work) throws Exception {
        try { work.execute(() -> true, (control, shown) -> shown.getAsBoolean()); }
        catch (IOException expected) {
            check("Windows shares are busy".equals(expected.getMessage()), "Saturation refused before queueing preparation");
            return;
        }
        throw new AssertionError("Expected busy admission");
    }
    private static void readyEventually(WindowsShareWork work) throws Exception {
        long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(3);
        for (;;) {
            try { work.execute(() -> true, (control, shown) -> shown.getAsBoolean()); ++checks; return; }
            catch (IOException busy) { if (System.nanoTime() > end) throw busy; Thread.yield(); }
        }
    }

    private static void stalled(String boundary) throws Exception {
        WindowsShareWork work = new WindowsShareWork(1, 150);
        CountDownLatch release = new CountDownLatch(1), ended = new CountDownLatch(1);
        AtomicInteger started = new AtomicInteger();
        long before = System.nanoTime();
        fails(work, (control, shown) -> {
            started.incrementAndGet();
            // Deliberately ignore interruption, like a noncooperative provider.
            try { waitFor(release); control.check(); shown.getAsBoolean(); }
            finally { ended.countDown(); }
        });
        check(System.nanoTime() - before < TimeUnit.SECONDS.toNanos(2), boundary + " caller bounded");
        for (int i = 0; i < 50; ++i) busy(work);
        check(started.get() == 1, boundary + " timed-out worker still owns admission");
        release.countDown();
        await(ended, boundary + " worker ended");
        readyEventually(work);
    }

    private static void blockedCancellation() throws Exception {
        WindowsShareWork work = new WindowsShareWork(1, 150);
        CountDownLatch cancelEntered = new CountDownLatch(1), releaseClose = new CountDownLatch(1);
        CountDownLatch workerEnded = new CountDownLatch(1);
        fails(work, (control, shown) -> {
            control.onCancel(() -> { cancelEntered.countDown(); waitFor(releaseClose); });
            try { waitFor(cancelEntered); control.check(); }
            finally { workerEnded.countDown(); }
        });
        await(cancelEntered, "cancel callback starts");
        await(workerEnded, "provider work ended");
        busy(work);
        releaseClose.countDown();
        readyEventually(work);
    }

    private static void canceledCopy() throws Exception {
        WindowsShareWork work = new WindowsShareWork(1, 5_000);
        AtomicBoolean active = new AtomicBoolean(true), shownUi = new AtomicBoolean();
        CountDownLatch reading = new CountDownLatch(1), closed = new CountDownLatch(1);
        CountDownLatch cleanup = new CountDownLatch(1), returned = new CountDownLatch(1);
        AtomicBoolean refused = new AtomicBoolean();
        File root = Files.createTempDirectory("share-work-copy-").toFile();
        Thread caller = new Thread(() -> {
            try {
                work.execute(active::get, (control, shown) -> {
                    WindowsShareFiles.Source source = new WindowsShareFiles.Source() {
                        @Override public String displayName() { return "actual.txt"; }
                        @Override public String extension() { return "txt"; }
                        @Override public InputStream open() throws IOException {
                            return control.watch(new InputStream() {
                                @Override public int read() {
                                    reading.countDown(); waitFor(closed); return -1;
                                }
                                @Override public void close() { closed.countDown(); }
                            });
                        }
                    };
                    try {
                        WindowsShareFiles files = WindowsShareFiles.copy(root, List.of(source),
                                control::live, WindowsShareFiles.MAX_BYTES, control::retain);
                        try { shownUi.set(true); shown.getAsBoolean(); }
                        finally { if (!files.delete()) control.retain(); }
                    } finally { cleanup.countDown(); }
                });
            } catch (IOException expected) { refused.set(true); }
            finally { returned.countDown(); }
        });
        caller.start();
        await(reading, "real copy entered stalled stream");
        active.set(false);
        await(returned, "caller cancellation returns");
        await(closed, "cancellation closes stream");
        await(cleanup, "copy cleanup ran");
        check(refused.get() && !shownUi.get(), "cancellation never reports shown");
        check(!WindowsShareFiles.hasCopies(root), "cancellation removes partial directory");
        readyEventually(work);
        check(root.delete(), "remove test root");
    }

    private static void windowsLifetime() throws Exception {
        WindowsShareWork work = new WindowsShareWork(2, 1_000);
        CountDownLatch windows = new CountDownLatch(1), ended = new CountDownLatch(2);
        AtomicBoolean active = new AtomicBoolean(true);
        WindowsShareWork.Work session = (control, shown) -> {
            shown.getAsBoolean();
            try { waitFor(windows); }
            finally { ended.countDown(); }
        };
        work.execute(active::get, session);
        work.execute(active::get, session);
        active.set(false); // chooser ended: existing Windows sessions remain owned.
        busy(work);
        windows.countDown();
        await(ended, "both Windows sessions complete");
        readyEventually(work);
        WindowsShareWork leaked = new WindowsShareWork(1, 1_000);
        fails(leaked, (control, shown) -> { control.retain(); throw new IOException("cleanup failed"); });
        busy(leaked);
    }

    private static void staleCopies() throws Exception {
        File root = Files.createTempDirectory("share-work-stale-").toFile();
        check(!WindowsShareFiles.hasCopies(root), "empty restart root");
        File recent = new File(root, "share-recent");
        check(recent.mkdir(), "recent orphan created");
        WindowsShareFiles.sweep(root, System.currentTimeMillis(), WindowsShareFiles.STALE_MS);
        check(WindowsShareFiles.hasCopies(root), "recent orphans prevent new copied bytes");
        check(recent.setLastModified(System.currentTimeMillis() - 2 * WindowsShareFiles.STALE_MS), "age orphan");
        WindowsShareFiles.sweep(root, System.currentTimeMillis(), WindowsShareFiles.STALE_MS);
        check(!WindowsShareFiles.hasCopies(root), "old orphans swept before admission");
        check(root.delete(), "remove restart root");
    }

    public static void main(String[] args) throws Exception {
        stalled("metadata");
        stalled("open");
        blockedCancellation();
        canceledCopy();
        windowsLifetime();
        staleCopies();
        System.out.println("WindowsShareWorkTest: " + checks + " checks passed");
    }
}
