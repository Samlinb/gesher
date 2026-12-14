// Copyright (C) 2026 The Gesher Authors; All rights reserved.
package com.gesher.app.webview;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.Map;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicLong;
import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/** A private extension-worker channel. Page URLs never establish an auth owner. */
final class WebViewAuthBridge {
    static final String EXTENSION = "njmgmkjdhpmipobhjndpkbpegchdmpge";
    static final String WORKER = "chrome-extension://" + EXTENSION + "/worker.js";
    interface Transport {
        void command(String session, String method, String parameters, long token);
        void session(String session, String target);
        void ready(boolean available);
        /** The bridge is unavailable; reason names the failed stage, never protocol or auth data. */
        default void unavailable(String reason) { ready(false); }
        /** Worker handshake progress: stage names and counts only, never protocol or auth data. */
        default void diagnostic(String message) {}
    }
    interface Scheduler {
        void post(Runnable work);
        void later(Runnable work, long milliseconds);
    }
    interface Prompt { void show(String url, String host, String realm, Reply reply); }
    interface Reply { void answer(boolean proceed, String user, String password); }
    private interface Completion { void done(JSONObject result) throws JSONException; }
    private static Broker broker;

    static final class Endpoint {
        final Transport transport;
        final Scheduler scheduler, coordinator;
        final Prompt prompt;
        final AtomicLong generation = new AtomicLong();
        final AtomicBoolean closed = new AtomicBoolean();
        final Map<String, Reply> replies = new ConcurrentHashMap<>();
        final Set<String> offered = ConcurrentHashMap.newKeySet();
        volatile Broker assigned;
        String target = "";
        boolean registered;
        Endpoint(Transport transport, Scheduler scheduler, Prompt prompt) {
            this(transport, scheduler, scheduler, prompt);
        }
        Endpoint(Transport transport, Scheduler scheduler, Scheduler coordinator, Prompt prompt) {
            this.transport = transport; this.scheduler = scheduler;
            this.coordinator = coordinator; this.prompt = prompt;
        }
        void installed(int status, String extensionId) {
            if (closed.get()) return;
            if (status < 0 || !EXTENSION.equals(extensionId)) {
                // HRESULT_FROM_WIN32(ERROR_TIMEOUT): the native setup deadline, not an install failure.
                transport.unavailable(status == 0x800705B4 ? "extension setup not finished within 15 s"
                        : status < 0 ? "extension install failed (0x" + Integer.toHexString(status) + ")"
                        : "installed extension has another identity");
                return;
            }
            Broker current;
            synchronized (WebViewAuthBridge.class) {
                if (broker == null) broker = new Broker(coordinator);
                current = broker; assigned = current;
            }
            current.scheduler.post(() -> { if (!closed.get()) current.add(this); });
        }
        void event(long token, int status, String method, String json, String session) {
            Broker current = assigned;
            if (current != null) current.scheduler.post(() -> {
                if (!closed.get()) current.receive(this, token, status, method, json, session);
            });
        }
        void stop() {
            generation.incrementAndGet(); replies.clear(); offered.clear();
            Broker current = assigned;
            if (current != null) current.scheduler.post(() -> current.cancel(this, false));
        }
        void close() {
            if (!closed.compareAndSet(false, true)) return;
            generation.incrementAndGet(); replies.clear(); offered.clear();
            Broker current = assigned;
            if (current != null) current.scheduler.post(() -> current.remove(this));
        }
        void unavailable(String reason) {
            generation.incrementAndGet(); replies.clear(); offered.clear();
            Broker current = assigned;
            if (current != null) current.scheduler.post(() -> current.unavailable(reason));
        }
        void offer(JSONObject message) throws JSONException {
            String ticket = message.getString("ticket");
            if (!Long.toString(generation.get()).equals(message.optString("generation"))) {
                assigned.dispatch(object("op", "respond", "targetId", target, "ticket", ticket, "proceed", false));
                return;
            }
            if (offered.size() >= 512) offered.clear();
            if (replies.containsKey(ticket) || !offered.add(ticket)) return;
            long issued = generation.get();
            AtomicBoolean answered = new AtomicBoolean();
            Broker current = assigned;
            Reply reply = (proceed, user, password) -> {
                if (!answered.compareAndSet(false, true) || closed.get()
                        || issued != generation.get() || replies.remove(ticket) == null) return;
                current.scheduler.post(() -> {
                    if (assigned != current || closed.get() || issued != generation.get()) return;
                    current.dispatch(object("op", "respond", "targetId", target,
                            "ticket", ticket, "proceed", proceed, "user", user == null ? "" : user,
                            "password", password == null ? "" : password));
                });
            };
            String url = message.getString("url"), host = message.optString("host"), realm = message.optString("realm");
            replies.put(ticket, reply);
            scheduler.post(() -> {
                if (closed.get() || generation.get() != issued || !replies.containsKey(ticket)) return;
                try { prompt.show(url, host, realm, reply); }
                catch (RuntimeException failure) { reply.answer(false, "", ""); }
            });
        }
    }

    private static final class Command {
        final Endpoint endpoint;
        final Completion completion;
        final String method;
        final long round;
        final boolean fenced;
        Command(Endpoint endpoint, Completion completion, String method, long round, boolean fenced) {
            this.endpoint = endpoint; this.completion = completion;
            this.method = method;
            this.round = round; this.fenced = fenced;
        }
    }
    private static final class Broker {
        final Scheduler scheduler;
        final ArrayList<Endpoint> endpoints = new ArrayList<>();
        final Map<String, Endpoint> targets = new HashMap<>();
        final Map<Long, Command> commands = new HashMap<>();
        Endpoint owner;
        String channel = "", binding = "";
        String epoch = "", session = "", workerTarget = "";
        long token, round;
        int context, wakeAttempts, retries;
        boolean ready, starting, serviceWorkerEnabled;
        // Handshake diagnostics: stage names and counts, never protocol or auth data.
        String stage = "";
        long startedAt;
        int polls, wakes, wakeAnswers, wakeStatus, lastTargets, lastWorkers, lastOwnTargets, workerContexts, otherContexts, workerEvents;
        int protocolErrors, lastProtocolError;
        String lastProtocolErrorMethod = "none";
        boolean workerSeen;
        Broker(Scheduler scheduler) { this.scheduler = scheduler; }
        void add(Endpoint endpoint) {
            if (endpoint.closed.get() || endpoints.contains(endpoint)) return;
            endpoints.add(endpoint); retries = 0;
            command(endpoint, "", "Target.getTargetInfo", object(), result -> {
                String id = result.getJSONObject("targetInfo").getString("targetId");
                if (id.isEmpty() || targets.containsKey(id)) throw new JSONException("Invalid target identity");
                endpoint.target = id;
                targets.put(id, endpoint);
                if (ready) register(endpoint); else if (!starting) start();
            });
        }
        void command(Endpoint endpoint, String sessionId, String method, JSONObject params, Completion callback) {
            if (endpoint == null || endpoint.closed.get()) return;
            if (commands.size() >= 256) { unavailable("too many DevTools commands in flight"); return; }
            long id = ++token;
            commands.put(id, new Command(endpoint, callback, method, round, !method.equals("Target.getTargetInfo")));
            endpoint.transport.command(sessionId, method, params.toString(), id);
        }
        void start() {
            owner = endpoints.stream().filter(value -> !value.closed.get() && !value.target.isEmpty())
                    .findFirst().orElse(null);
            if (owner == null) return;
            starting = true; ready = false;
            wakeAttempts = 0; serviceWorkerEnabled = false;
            // A timed-out session's fire-and-forget removeBinding can finish
            // after the next session attaches to the same live worker. Give
            // each admission its own binding and channel so old cleanup cannot
            // remove or unregister the new session's authenticated endpoint.
            channel = UUID.randomUUID().toString();
            binding = "gesherAuth_" + channel.replace("-", "");
            epoch = UUID.randomUUID().toString(); session = ""; workerTarget = ""; context = 0;
            stage = "discovery"; startedAt = System.nanoTime();
            polls = wakes = wakeAnswers = wakeStatus = lastTargets = lastWorkers = lastOwnTargets = workerContexts = otherContexts = workerEvents = 0;
            protocolErrors = lastProtocolError = 0;
            lastProtocolErrorMethod = "none";
            workerSeen = false;
            long attempt = ++round;
            scheduler.later(() -> {
                if (attempt == round && !ready) unavailable("extension worker not ready within 10 s (" + progress() + ")", true);
            }, 10000);
            command(owner, "", "Target.setDiscoverTargets", object("discover", true), result -> discover(attempt));
        }
        void discover(long attempt) {
            if (attempt != round || owner == null || owner.closed.get()) return;
            command(owner, "", "Target.getTargets", object(), result -> {
                JSONArray list = result.getJSONArray("targetInfos");
                String id = "";
                polls++; lastTargets = list.length(); lastWorkers = 0; lastOwnTargets = 0;
                for (int i = 0; i < list.length(); i++) {
                    JSONObject info = list.getJSONObject(i);
                    if ("service_worker".equals(info.optString("type"))) lastWorkers++;
                    if (info.optString("url").startsWith("chrome-extension://" + EXTENSION + "/")) lastOwnTargets++;
                    if (id.isEmpty() && WORKER.equals(info.optString("url")) && "service_worker".equals(info.optString("type"))) {
                        id = info.getString("targetId");
                    }
                }
                if (id.isEmpty()) {
                    // Wake requests are best effort and never gate discovery: a startWorker
                    // answer can be withheld while the worker is still installing, and the
                    // target listing is the readiness signal.
                    if (wakeAttempts++ % 5 == 0) wake();
                    scheduler.later(() -> discover(attempt), 100);
                    return;
                }
                // A listed target can still need active startup, including a
                // warmed-up worker's paused global scope. Wake once without
                // waiting for its answer before continuing the handshake.
                if (wakes == 0) wake();
                workerTarget = id; workerSeen = true; stage = "attach";
                command(owner, "", "Target.attachToTarget", object("targetId", id, "flatten", true), attached -> {
                    session = attached.getString("sessionId");
                    owner.transport.session(session, workerTarget);
                    // A discovered service-worker target can still be waiting for
                    // its debugger before its Runtime agent processes enable.
                    // Resume the exact admitted worker without waiting for enable
                    // (which would deadlock that startup). This grants no auth
                    // consent: context, binding and worker hello remain required.
                    command(owner, session, "Runtime.runIfWaitingForDebugger", object(), resumed -> {});
                    enableWorker(attempt, true);
                });
            });
        }
        void enableWorker(long attempt, boolean recoverMissingContext) {
            stage = "worker Runtime enable";
            command(owner, session, "Runtime.enable", object(), enabled -> {
                stage = "worker context";
                if (context != 0 || !recoverMissingContext) { bind(attempt); return; }
                // Fresh sessions receive their context from Runtime.enable.
                // Runtime 131 can stall a disable issued before that first
                // enable. Reset only when an enabled session did not repeat
                // its context event, allowing the usual event delivery turn.
                scheduler.later(() -> {
                    if (attempt != round || !starting || owner == null || owner.closed.get()) return;
                    if (context != 0) { bind(attempt); return; }
                    stage = "worker Runtime reset";
                    command(owner, session, "Runtime.disable", object(), disabled -> {
                        context = 0;
                        enableWorker(attempt, false);
                    });
                }, 100);
            });
        }
        void wake() {
            wakes++;
            if (!serviceWorkerEnabled) {
                serviceWorkerEnabled = true;
                command(owner, "", "ServiceWorker.enable", object(), enabled -> {});
            }
            command(owner, "", "ServiceWorker.startWorker",
                    object("scopeURL", "chrome-extension://" + EXTENSION + "/"), woke -> wakeAnswers++);
        }
        void hello() {
            if (starting) dispatch(object("op", "hello", "binding", binding, "bootTarget", owner.target));
        }
        void bind(long attempt) {
            if (attempt != round || !starting || owner == null) return;
            if (context == 0) { scheduler.later(() -> bind(attempt), 100); return; }
            stage = "binding";
            command(owner, session, "Runtime.addBinding", object("name", binding,
                    "executionContextId", context), bound -> { stage = "worker hello"; hello(); });
        }
        void dispatch(JSONObject message) {
            if ((!starting && !ready) || owner == null || owner.closed.get() || session.isEmpty()) return;
            try { message.put("epoch", epoch); message.put("channel", channel); } catch (JSONException impossible) { throw new AssertionError(impossible); }
            command(owner, session, "Runtime.evaluate", object("expression",
                    "globalThis.gesherAuthDispatch(" + message + ")", "returnByValue", true,
                    "contextId", context), result -> {
                if (result.has("exceptionDetails")) {
                    if (starting) scheduler.later(this::hello, 100); else unavailable("worker dispatch raised an exception");
                } else if (starting && message.optString("op").equals("hello")
                        && (result.optJSONObject("result") == null
                            || !result.optJSONObject("result").optBoolean("value", false))) {
                    stage = "worker listener initialization";
                    JSONObject remote = result.optJSONObject("result");
                    JSONObject state = remote == null ? null : remote.optJSONObject("value");
                    String reason = state == null ? "" : state.optString("reason");
                    // Only fixed diagnostic states, never extension exceptions,
                    // credentials, request URLs or other arbitrary worker data.
                    if (reason.equals("binding-unavailable") || reason.equals("web-request-unavailable")
                            || reason.matches("listener-on(BeforeRequest|AuthRequired|Completed|ErrorOccurred)-(unavailable|registration-failed)")) {
                        stage = "worker " + reason;
                    }
                    scheduler.later(this::hello, 100);
                }
            });
        }
        void register(Endpoint endpoint) {
            if (!endpoint.target.isEmpty() && !endpoint.closed.get()) {
                dispatch(object("op", "register", "targetId", endpoint.target, "generation", Long.toString(endpoint.generation.get())));
            }
        }
        void receive(Endpoint endpoint, long id, int status, String method, String json, String eventSession) {
            try {
                if (id != 0) {
                    Command pending = commands.remove(id);
                    if (pending == null || pending.endpoint != endpoint || endpoint.closed.get()
                            || pending.fenced && pending.round != round) {
                        if (status >= 0 && method.equals("Target.attachToTarget")) detachLate(endpoint, json);
                        return;
                    }
                    boolean wakeCommand = method.equals("ServiceWorker.enable") || method.equals("ServiceWorker.startWorker");
                    if (status < 0 && !wakeCommand) { unavailable("DevTools " + method + " failed (" + status + ")", true); return; }
                    if (status < 0) wakeStatus = status;
                    JSONObject result = status < 0 ? object() : new JSONObject(json);
                    if (result.has("error")) {
                        protocolErrors++;
                        JSONObject error = result.optJSONObject("error");
                        lastProtocolError = error == null ? 0 : error.optInt("code");
                        lastProtocolErrorMethod = pending.method;
                    }
                    pending.completion.done(result);
                    return;
                }
                if (endpoint != owner || (!ready && !starting)) return;
                JSONObject event = new JSONObject(json);
                if (method.equals("Runtime.executionContextCreated") && session.equals(eventSession)) {
                    JSONObject info = event.getJSONObject("context");
                    String origin = info.optString("origin");
                    JSONObject auxiliary = info.optJSONObject("auxData");
                    if ((origin.equals(WORKER) || origin.equals("chrome-extension://" + EXTENSION)
                            || origin.equals("chrome-extension://" + EXTENSION + "/"))
                            && (auxiliary == null || auxiliary.optBoolean("isDefault", false))) {
                        context = info.getInt("id"); workerContexts++;
                    } else otherContexts++;
                    return;
                }
                if ((method.equals("Runtime.executionContextsCleared")
                        || method.equals("Runtime.executionContextDestroyed")
                        && event.optInt("executionContextId") == context) && session.equals(eventSession)) {
                    restart(); return;
                }
                if (method.equals("Target.targetCreated") || method.equals("Target.targetInfoChanged")) {
                    JSONObject info = event.optJSONObject("targetInfo");
                    if (info != null && WORKER.equals(info.optString("url"))) workerEvents++;
                    return;
                }
                if (method.equals("Target.targetDestroyed")) {
                    if (workerTarget.equals(event.optString("targetId"))) restart();
                    return;
                }
                if (method.equals("Target.detachedFromTarget")) {
                    // Chromium still names the target here; another session of the same worker
                    // (one detachLate just closed) detaching does not end the current session.
                    String detached = event.optString("sessionId");
                    if (detached.isEmpty() ? workerTarget.equals(event.optString("targetId"))
                            : detached.equals(session)) restart();
                    return;
                }
                if (!method.equals("Runtime.bindingCalled") || !session.equals(eventSession)
                        || !binding.equals(event.optString("name"))
                        || context == 0 || event.optInt("executionContextId") != context) return;
                JSONObject message = new JSONObject(event.getString("payload"));
                if (message.optInt("version") != 1 || !epoch.equals(message.optString("epoch"))
                        || !channel.equals(message.optString("channel"))) return;
                String kind = message.getString("event");
                if (kind.equals("ready")) {
                    owner.transport.diagnostic("HTTP authentication bridge ready (" + progress() + ")");
                    ready = true; starting = false; retries = 0;
                    for (Endpoint view : endpoints) register(view);
                    return;
                }
                if (kind.equals("unavailable")) { unavailable("worker could not list DevTools targets"); return; }
                Endpoint view = targets.get(message.optString("targetId"));
                if (view == null || view.closed.get()) return;
                if (kind.equals("registered")) {
                    view.registered = true; view.transport.ready(true);
                } else if (kind.equals("registrationFailed")) {
                    view.transport.unavailable("worker refused the view registration");
                } else if (kind.equals("auth") && view.registered) {
                    view.offer(message);
                } else if (kind.equals("ended")) view.replies.remove(message.optString("ticket"));
            } catch (JSONException | RuntimeException failure) {
                // Never log raw protocol/authentication data or parse exception text.
                unavailable("a bridge message could not be handled");
            }
        }
        /**
         * A worker attach answered after its handshake round was abandoned (the bridge became
         * unavailable, restarted or lost its views meanwhile): the DevTools session it opened
         * belongs to no round, so it is detached instead of staying attached to the worker for
         * the view's lifetime. Every tokened command on a view's transport is the bridge's, so
         * the session is too. A malformed late answer must not fail the current round.
         */
        void detachLate(Endpoint endpoint, String json) {
            if (endpoint.closed.get()) return;
            String late;
            try { late = new JSONObject(json).optString("sessionId"); } catch (JSONException malformed) { return; }
            if (late.isEmpty() || late.equals(session)) return;
            endpoint.transport.command("", "Target.detachFromTarget", object("sessionId", late).toString(), 0);
        }
        String progress() {
            return "stage " + stage + ", " + (System.nanoTime() - startedAt) / 1000000 + " ms, "
                    + polls + " target polls (last: " + lastTargets + " targets, " + lastWorkers
                    + " service workers, " + lastOwnTargets + " of the extension), " + wakes + " wake requests, " + wakeAnswers + " answered"
                    + (wakeStatus < 0 ? " (last failed 0x" + Integer.toHexString(wakeStatus) + ")" : "")
                    + ", worker target " + (workerSeen ? "seen" : "not seen") + ", " + workerContexts
                    + " worker contexts, " + otherContexts + " other contexts, " + workerEvents + " worker target events, "
                    + protocolErrors + " protocol errors (last method " + lastProtocolErrorMethod
                    + ", code " + lastProtocolError + ")";
        }
        void cancel(Endpoint endpoint, boolean remove) {
            if (!endpoint.target.isEmpty()) dispatch(object("op", remove ? "unregister" : "cancelTarget",
                    "targetId", endpoint.target, "generation", Long.toString(endpoint.generation.get())));
        }
        void remove(Endpoint endpoint) {
            cancel(endpoint, true);
            endpoints.remove(endpoint);
            targets.remove(endpoint.target);
            commands.entrySet().removeIf(entry -> entry.getValue().endpoint == endpoint);
            if (owner == endpoint) restart();
            if (endpoints.isEmpty()) {
                ++round; commands.clear();
                synchronized (WebViewAuthBridge.class) { if (broker == this) broker = null; }
            }
        }
        void restart() {
            retire();
            ++round; ready = false; starting = false;
            commands.entrySet().removeIf(entry -> entry.getValue().fenced || entry.getValue().endpoint.closed.get());
            for (Endpoint endpoint : endpoints) {
                endpoint.registered = false; endpoint.generation.incrementAndGet(); endpoint.replies.clear();
            }
            start();
        }
        void unavailable(String reason) { unavailable(reason, false); }
        /**
         * Reports the bridge unavailable to every view. A handshake that only timed out or lost
         * a DevTools command is tried again with backoff while views remain, so a slow worker
         * start does not leave the views without authentication for their lifetime. Until a
         * retry succeeds, challenges are cancelled as before; nothing is answered on the
         * application's behalf.
         */
        void unavailable(String reason, boolean retry) {
            if (!starting && !ready) return;
            retire();
            long failed = ++round; starting = false; ready = false; commands.clear();
            boolean again = retry && retries < 5 && !endpoints.isEmpty();
            for (Endpoint endpoint : endpoints) {
                endpoint.generation.incrementAndGet(); endpoint.replies.clear(); endpoint.registered = false;
                endpoint.transport.unavailable(again ? reason + "; retrying" : reason);
            }
            if (!again) return;
            long delay = 1000L << retries++;
            scheduler.later(() -> { if (round == failed && !starting && !ready) start(); }, delay);
        }
        void retire() {
            if (owner != null && !owner.closed.get() && !session.isEmpty()) {
                JSONObject shutdown = object("op", "shutdown", "epoch", epoch, "channel", channel);
                owner.transport.command(session, "Runtime.evaluate", object("expression",
                        "globalThis.gesherAuthDispatch(" + shutdown + ")", "contextId", context).toString(), 0);
                owner.transport.command(session, "Runtime.removeBinding", object("name", binding).toString(), 0);
                owner.transport.command("", "Target.detachFromTarget", object("sessionId", session).toString(), 0);
                owner.transport.session(session, "");
            }
        }
    }
    private static JSONObject object(Object... values) {
        JSONObject result = new JSONObject();
        try { for (int i = 0; i < values.length; i += 2) result.put((String) values[i], values[i + 1]); }
        catch (JSONException impossible) { throw new AssertionError(impossible); }
        return result;
    }
}
