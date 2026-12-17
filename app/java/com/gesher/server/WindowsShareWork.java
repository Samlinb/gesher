/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.FilterInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InterruptedIOException;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.Future;
import java.util.concurrent.Semaphore;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import java.util.function.BooleanSupplier;

/** Owns admission through provider work, Windows completion and cleanup. */
final class WindowsShareWork {
    static final int MAX_SESSIONS = 2;
    static final long PREPARE_MS = 30_000;
    static final WindowsShareWork SHARES = new WindowsShareWork(MAX_SESSIONS, PREPARE_MS);
    private final Semaphore slots;
    private final long prepareMs;
    private final ThreadPoolExecutor workers;
    private final ThreadPoolExecutor cancelers;

    interface Work {
        void run(Control control, BooleanSupplier shown) throws IOException;
    }

    WindowsShareWork(int maximum, long prepareMs) {
        slots = new Semaphore(maximum);
        this.prepareMs = prepareMs;
        workers = pool(maximum, "windows-share");
        cancelers = pool(maximum, "windows-share-cancel");
    }

    private static ThreadPoolExecutor pool(int maximum, String name) {
        return new ThreadPoolExecutor(maximum, maximum, 0, TimeUnit.MILLISECONDS,
                new ArrayBlockingQueue<>(maximum), task -> {
                    Thread thread = new Thread(task, name);
                    thread.setDaemon(true);
                    return thread;
                });
    }

    void execute(BooleanSupplier active, Work work) throws IOException {
        if (!slots.tryAcquire()) throw new IOException("Windows shares are busy");
        Control control = new Control(active, prepareMs, cancelers);
        try { workers.execute(() -> {
            synchronized (control) { control.worker = Thread.currentThread(); }
            try {
                control.check();
                work.run(control, control::shown);
            } catch (IOException | RuntimeException failure) {
                synchronized (control) { control.failure = failure; }
            } finally {
                Future<?> cancellation;
                synchronized (control) {
                    control.ended = true;
                    cancellation = control.cancellation;
                    control.notifyAll();
                }
                // A provider's cancel/close can also stall: it owns this slot too.
                if (cancellation != null) {
                    boolean interrupted = false;
                    for (;;) {
                        try { cancellation.get(); break; }
                        catch (InterruptedException ignored) { interrupted = true; }
                        catch (ExecutionException failed) { break; }
                    }
                    if (interrupted) Thread.currentThread().interrupt();
                }
                if (!control.retained) slots.release();
            }
        }); } catch (RuntimeException | Error failure) {
            slots.release();
            throw new IOException("Cannot start Windows share worker", failure);
        }
        synchronized (control) {
            while (!control.showing && !control.ended) {
                if (!control.live()) {
                    control.cancel();
                    throw new InterruptedIOException("Windows share preparation canceled or timed out");
                }
                try { control.wait(25); }
                catch (InterruptedException interrupted) {
                    control.cancel();
                    Thread.currentThread().interrupt();
                    throw new InterruptedIOException("Windows share interrupted");
                }
            }
            if (!control.showing) throw new IOException("Windows share did not show", control.failure);
        }
    }

    static final class Control {
        private final BooleanSupplier active;
        private final long deadline;
        private boolean canceled, showing, ended;
        private Runnable hook;
        private Future<?> cancellation;
        private Thread worker;
        private final ThreadPoolExecutor cancelers;
        private Throwable failure;
        private volatile boolean retained;

        Control(BooleanSupplier active, long prepareMs, ThreadPoolExecutor cancelers) {
            this.cancelers = cancelers;
            this.active = active;
            deadline = System.nanoTime() + prepareMs * 1_000_000L;
        }
        synchronized boolean live() {
            return !canceled && (showing || (System.nanoTime() - deadline < 0 && active.getAsBoolean()));
        }
        synchronized void check() throws InterruptedIOException {
            if (!live()) throw new InterruptedIOException("Windows share preparation canceled or timed out");
        }
        synchronized void onCancel(Runnable action) throws InterruptedIOException {
            check();
            hook = action;
        }
        synchronized void clear(Runnable action) { if (hook == action) hook = null; }
        void retain() { retained = true; }
        synchronized boolean shown() {
            if (!live()) return false;
            showing = true;
            hook = null;
            notifyAll();
            return true;
        }
        private synchronized void cancel() {
            if (ended || canceled) return;
            canceled = true;
            Runnable action = hook;
            if (worker != null) worker.interrupt();
            if (action == null) return;
            try { cancellation = cancelers.submit(() -> {
                try { action.run(); } catch (RuntimeException ignored) { /* best effort */ }
            }); } catch (RuntimeException | Error unavailable) { cancellation = null; }
        }
        InputStream watch(InputStream stream) throws IOException {
            if (stream == null) return null;
            Runnable close = () -> { try { stream.close(); } catch (IOException ignored) { } };
            try { onCancel(close); }
            catch (IOException canceled) { stream.close(); throw canceled; }
            return new FilterInputStream(stream) {
                @Override public void close() throws IOException {
                    try { super.close(); } finally { clear(close); }
                }
            };
        }
    }
}
