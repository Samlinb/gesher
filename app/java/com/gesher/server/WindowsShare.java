/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.content.ClipData;
import android.content.Intent;
import android.net.Uri;
import android.os.Parcelable;
import com.gesher.app.locale.SystemLocale;
import com.gesher.app.locale.UiMessages;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collection;
import java.util.List;
import java.util.function.BooleanSupplier;

/**
 * Windows' Share UI as a system choice of an ACTION_CHOOSER whose target is
 * ACTION_SEND or ACTION_SEND_MULTIPLE (docs/windows-share.md). IntentChooser does not
 * offer it when exactly one Android app handles the share; that app opens directly.
 *
 * <p>It is not an Android component. Like the chooser's copy action or the system
 * picker, choosing it launches no activity, sends no chosen-component callback
 * (IntentResolver's ChooserActivity.maybeSendShareResult reports only a resolved
 * component) and ends the chooser, whose result recipient then receives
 * RESULT_CANCELED as when ChooserActivity finishes without forwarding a target.
 * ACTION_SEND itself has no result.
 *
 * <p>Windows receives exactly the application's content: EXTRA_SUBJECT (or the
 * share's title) as the DataPackage title, EXTRA_TEXT as text, EXTRA_HTML_TEXT as
 * HTML and each EXTRA_STREAM as a read-only file copy. A stream is read only when
 * the sender could grant it to a recipient that has no access of its own, the
 * check Android applies when the chooser forwards the stream to a chosen app. A
 * payload Windows cannot represent faithfully (a non-content stream, several
 * texts, recipients, a ClipData URI that is neither a stream nor a text share's
 * preview image) gets no Windows Share choice rather than a reduced or altered
 * share. Empty or blank recipient arrays name no one and do not withhold it.
 *
 * <p>A text share may carry the image Android's sharesheet shows as its preview
 * (Android 10+: ACTION_SEND with EXTRA_TEXT, no EXTRA_STREAM, and the image as the
 * only ClipData URI; IntentResolver's text preview shows the first ClipData item's
 * URI, and the targets read EXTRA_TEXT). Windows is then given that image as the
 * package's DataPackagePropertySet.Thumbnail, which the Share UI shows and a share
 * target may read (ShareOperation.Data.Properties.Thumbnail), as the app chosen in
 * Android's sharesheet gets a read grant to the ClipData URI. It is never added as a
 * file, bitmap or storage item, so the target gets the text plus that thumbnail.
 */
final class WindowsShare {
    private static final int TITLE_CHARS = 1024;
    /** The largest preview image Windows is given; it is read and copied like a stream. */
    static final long MAX_PREVIEW_BYTES = 16L << 20;

    /**
     * The share content of a SEND target, as the sender supplied it. {@code preview} is
     * the ClipData URI of a text share's preview image (see the class comment), or null;
     * it is only a candidate until its provider reports an image type ({@link #previewType}).
     * Windows is given it as the package's Thumbnail, which the share target may read.
     */
    record Payload(CharSequence subject, CharSequence title, String text, String html, String type,
            List<Uri> streams, Uri preview) {
        Payload {
            streams = List.copyOf(streams);
        }
    }

    /** Whether a provider's MIME type makes a preview candidate an image Windows may show. */
    static boolean previewType(String type) {
        if (type == null) return false;
        String normalized = Intent.normalizeMimeType(type);
        return normalized.startsWith("image/") && normalized.length() > "image/".length()
                && !normalized.contains("*");
    }

    /** The chooser row, in the language of Gesher's other host UI (tools/i18n/messages.json). */
    static String label() {
        return UiMessages.text("intent_chooser_windows_share", SystemLocale.locales().toLanguageTags());
    }

    /** A sender's streams, read only after its delegation was checked. */
    interface Streams {
        InputStream open(Uri uri) throws IOException;
        /** OpenableColumns.DISPLAY_NAME, or null. */
        String displayName(Uri uri);
        /** The provider's MIME type, or null. */
        String type(Uri uri);
    }

    interface Backend {
        boolean available();
        /**
         * Shows Windows' Share UI for this content from the window of {@code ownerPid}.
         * {@code preview} (or null) is an image file set only as the package's Thumbnail,
         * which the Share UI shows and the share target may read; if Windows cannot use
         * it, the share goes on without it (logged).
         * Returns once the UI is showing; throws when it cannot be shown (or
         * {@code active} turned false first), after releasing its native state.
         */
        Session show(String title, String text, String html, List<File> files, File preview,
                int ownerPid, BooleanSupplier active) throws IOException;
    }

    interface Session {
        /**
         * Blocks until the share is over (share_win.h ShareEnd: completed, every package
         * destroyed, or a short grace period after a dismissal); called once.
         */
        void awaitEnd();
    }

    private WindowsShare() {}

    /** The payload of an implicit SEND/SEND_MULTIPLE target, or null when not offered. */
    static Payload payload(Intent target) {
        if (target == null || target.getComponent() != null || target.getPackage() != null
                || target.getSelector() != null) return null;
        String action = target.getAction();
        boolean multiple = Intent.ACTION_SEND_MULTIPLE.equals(action);
        if (!multiple && !Intent.ACTION_SEND.equals(action)) return null;
        try {
            // A DataPackage has no recipients; sharing without them would drop them.
            if (recipients(target.getExtra(Intent.EXTRA_EMAIL)) || recipients(target.getExtra(Intent.EXTRA_CC))
                    || recipients(target.getExtra(Intent.EXTRA_BCC))) return null;
            String text = single(target.getExtra(Intent.EXTRA_TEXT));
            String html = single(target.getExtra(Intent.EXTRA_HTML_TEXT));
            if (text == INVALID || html == INVALID) return null;
            Object subject = target.getExtra(Intent.EXTRA_SUBJECT);
            Object title = target.getExtra(Intent.EXTRA_TITLE);
            if (subject != null && !(subject instanceof CharSequence)) return null;
            if (title != null && !(title instanceof CharSequence)) return null;
            List<Uri> streams = new ArrayList<>();
            Object raw = target.getExtra(Intent.EXTRA_STREAM);
            if (raw != null) {
                if (!multiple) {
                    if (!(raw instanceof Uri uri)) return null;
                    streams.add(uri);
                } else {
                    if (!(raw instanceof ArrayList<?> list)) return null;
                    for (Object item : list) {
                        if (!(item instanceof Uri uri)) return null;
                        streams.add(uri);
                    }
                }
            }
            if (streams.size() > WindowsShareFiles.MAX_FILES) return null;
            for (Uri uri : streams) {
                // file:// and other schemes expose paths the sender alone may read;
                // only provider URIs carry Android's delegable access.
                if (!"content".equals(uri.getScheme()) || uri.getAuthority() == null) return null;
            }
            // Only EXTRA_STREAM is copied; a URI carried in ClipData alone would be lost.
            // The one exception is a text share's preview image: an ACTION_SEND without
            // streams whose only non-stream ClipData URI is the first item's (the one
            // Android's sharesheet previews), a content:// URI. The chooser offers it only
            // once its provider reports an image type; Windows gets it only as the
            // package's Thumbnail, which the share target may read.
            Uri preview = null;
            ClipData clip = target.getClipData();
            if (clip != null) {
                for (int i = 0; i < clip.getItemCount(); ++i) {
                    Uri uri = clip.getItemAt(i).getUri();
                    if (uri == null || streams.contains(uri)) continue;
                    if (multiple || !streams.isEmpty() || i != 0 || !"content".equals(uri.getScheme())
                            || uri.getAuthority() == null) return null;
                    preview = uri;
                }
            }
            if (text == null && html == null && streams.isEmpty()) return null;
            return new Payload((CharSequence) subject, (CharSequence) title, text, html,
                    target.getType(), streams, preview);
        } catch (RuntimeException unreadable) {
            return null;  // e.g. a Parcelable the server cannot unparcel
        }
    }

    private static final String INVALID = new String("invalid");

    /**
     * Whether a recipient extra names anyone. A null or blank string, or an
     * array or collection (either possibly empty) whose elements are all null
     * or blank strings, names no one and is treated as absent; any other value
     * is kept as recipients.
     */
    private static boolean recipients(Object value) {
        if (value == null) return false;
        if (value instanceof CharSequence text) return !text.toString().isBlank();
        Iterable<?> items;
        if (value instanceof Object[] array) {
            items = Arrays.asList(array);
        } else if (value instanceof Collection<?> collection) {
            items = collection;
        } else {
            return true;
        }
        for (Object item : items) {
            if (item == null) continue;
            if (!(item instanceof CharSequence text) || !text.toString().isBlank()) return true;
        }
        return false;
    }

    /** A CharSequence extra, or a one-element list of one (SEND_MULTIPLE). */
    private static String single(Object value) {
        if (value == null) return null;
        if (value instanceof CharSequence text) return text.toString();
        if (value instanceof ArrayList<?> list) {
            if (list.isEmpty()) return null;
            // Windows has one text per share; joining several would alter the content.
            if (list.size() == 1 && list.get(0) instanceof CharSequence) return list.get(0).toString();
        }
        return INVALID;
    }

    /**
     * Windows requires a title. EXTRA_SUBJECT is the message subject Windows targets
     * (mail) use it for; otherwise the target's or chooser's EXTRA_TITLE, then the
     * sender's label.
     */
    static String title(Payload payload, Intent chooser, String senderLabel) {
        CharSequence chosen = payload.subject();
        if (empty(chosen)) chosen = payload.title();
        if (empty(chosen) && chooser != null) chosen = chooser.getCharSequenceExtra(Intent.EXTRA_TITLE);
        if (empty(chosen)) chosen = senderLabel;
        String value = empty(chosen) ? "Shared content" : chosen.toString();
        value = value.replace('\0', ' ').replace('\r', ' ').replace('\n', ' ').trim();
        if (value.isEmpty()) value = "Shared content";
        return value.substring(0, Math.min(TITLE_CHARS, value.length()));
    }

    private static boolean empty(CharSequence value) {
        return value == null || value.toString().trim().isEmpty();
    }

    // --- The Windows backend (compat/devices/share_jni.cc) ---------------------------

    private static final int PREPARING = 0, SHOWING = 1;

    static final Backend WINDOWS = new Backend() {
        @Override public boolean available() {
            try { return nativeAvailable(); }
            catch (LinkageError unavailable) { return false; }
        }

        @Override public Session show(String title, String text, String html, List<File> files,
                File preview, int ownerPid, BooleanSupplier active) throws IOException {
            String[] paths = new String[files.size()];
            for (int i = 0; i < paths.length; ++i) paths[i] = Zygote.windowsPath(files.get(i).getAbsolutePath());
            String previewPath = preview == null ? null : Zygote.windowsPath(preview.getAbsolutePath());
            final long handle;
            try { handle = nativeStart(title, text, html, paths, previewPath, ownerPid); }
            catch (LinkageError unavailable) { throw new IOException("Windows Share is unavailable"); }
            if (handle == 0) throw new IOException("Windows Share could not start");
            // error[0]: the session's failure; error[1]: why Windows shows no preview image.
            int[] error = new int[2];
            int state = PREPARING;
            boolean canceled = false;
            while (state == PREPARING) {
                state = nativeAwait(handle, PREPARING, 100, error);
                if (state == PREPARING && !canceled && !active.getAsBoolean()) {
                    nativeCancel(handle);
                    canceled = true;
                }
            }
            if (state != SHOWING) {
                nativeRelease(handle);
                throw new IOException(String.format("Windows Share failed: HRESULT 0x%08x", error[0]));
            }
            boolean[] reported = {false};
            reportPreview(error, reported);
            return () -> {
                int now = SHOWING;
                while (now == SHOWING) {
                    now = nativeAwait(handle, SHOWING, 60_000, error);
                    reportPreview(error, reported);
                }
                nativeRelease(handle);
            };
        }
    };

    /** Windows could not use the preview image; the share went on without it. Logged once. */
    private static void reportPreview(int[] error, boolean[] reported) {
        if (error[1] == 0 || reported[0]) return;
        reported[0] = true;
        SystemServer.log(String.format("windows share: shared without its preview image: HRESULT 0x%08x", error[1]));
    }

    private static native boolean nativeAvailable();
    private static native long nativeStart(String title, String text, String html, String[] paths,
            String preview, int ownerPid);
    private static native int nativeAwait(long session, int seen, int timeoutMs, int[] error);
    private static native void nativeCancel(long session);
    private static native void nativeRelease(long session);
}
