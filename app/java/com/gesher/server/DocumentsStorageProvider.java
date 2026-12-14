/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import android.Manifest;
import android.app.ContentProviderHolder;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.pm.ApplicationInfo;
import android.content.pm.ProviderInfo;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Binder;
import android.os.CancellationSignal;
import android.os.FileUtils;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.util.Log;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.nio.file.ClosedWatchServiceException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardWatchEventKinds;
import java.nio.file.WatchKey;
import java.nio.file.WatchService;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

/**
 * The local filesystem behind the Windows document picker. The framework's
 * DocumentsProvider owns URI dispatch, tree enforcement and operation permissions;
 * ContentProvider.Transport owns Binder access. Portable Windows IDs also name
 * the local consent context; a copied grant cannot reach a different PC's file.
 */
public final class DocumentsStorageProvider extends DocumentsProvider {
    public static final String AUTHORITY = "com.gesher.documents";
    private static final String ROOT_ID = "local";
    private static final String[] ROOT_COLUMNS = {Root.COLUMN_ROOT_ID, Root.COLUMN_FLAGS,
            Root.COLUMN_TITLE, Root.COLUMN_DOCUMENT_ID, Root.COLUMN_AVAILABLE_BYTES,
            Root.COLUMN_CAPACITY_BYTES, Root.COLUMN_MIME_TYPES};
    private static final String[] DOCUMENT_COLUMNS = {Document.COLUMN_DOCUMENT_ID,
            Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE, Document.COLUMN_FLAGS,
            Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED};

    private final ProviderInfo mInfo;
    private final UriGrants mGrants;
    private final CallerIdentity mCallers;
    private final Map<String, DirectoryQueries> mChildQueries = new HashMap<>();
    private final Map<WatchKey, Set<DirectoryQueries>> mChildWatchKeys = new HashMap<>();
    private WatchService mChildWatchService;
    final ContentProviders.RegisteredProvider registration;

    DocumentsStorageProvider(ContentProviders providers, UriGrants grants) {
        mGrants = java.util.Objects.requireNonNull(grants);
        mCallers = providers.callers();
        mInfo = new ProviderInfo();
        ApplicationInfo app = new ApplicationInfo();
        app.packageName = "android";
        app.processName = "system";
        app.uid = Process.SYSTEM_UID;
        app.flags = ApplicationInfo.FLAG_SYSTEM | ApplicationInfo.FLAG_PERSISTENT;
        app.enabled = true;
        mInfo.applicationInfo = app;
        mInfo.packageName = app.packageName;
        mInfo.processName = app.processName;
        mInfo.name = getClass().getName();
        mInfo.authority = AUTHORITY;
        mInfo.enabled = true;
        mInfo.exported = true;
        mInfo.grantUriPermissions = true;
        mInfo.readPermission = Manifest.permission.MANAGE_DOCUMENTS;
        mInfo.writePermission = Manifest.permission.MANAGE_DOCUMENTS;
        mInfo.flags = ProviderInfo.FLAG_SINGLE_USER;
        // Register the actual instance before durable grants load at boot. Clients
        // only receive the transport through holder(), after real attachInfo.
        registration = new ContentProviders.RegisteredProvider(mInfo, getIContentProvider());
        providers.registerProvider(registration);
    }

    public ProviderInfo providerInfo() { return new ProviderInfo(mInfo); }

    synchronized ContentProviderHolder holder() {
        if (getContext() == null) attachTo(android.app.GesherSettingsContext.get());
        ContentProviderHolder result = new ContentProviderHolder(providerInfo());
        result.provider = getIContentProvider();
        result.noReleaseNeeded = true;
        return result;
    }

    /** Tests use this same attachInfo path with an explicit fixture context. */
    synchronized void attachTo(Context base) {
        if (getContext() != null) return;
        attachInfo(new ContextWrapper(java.util.Objects.requireNonNull(base)) {
            // ContentProvider.checkPermission heads its attribution chain with this context's
            // source. This server process's own uid is not the system's (Process.myUid is an
            // app uid here), so name the provider's real identity, as CallLogProvider does:
            // otherwise every path-permission check of an app caller is refused.
            @Override public android.content.AttributionSource getAttributionSource() {
                return ContentProviders.systemDataSource();
            }
            @Override public int checkUriPermission(Uri uri, int pid, int uid, int modes) {
                return mGrants.check(uri, pid, uid, modes, 0);
            }
            @Override public void grantUriPermission(String target, Uri uri, int modes) {
                mGrants.grantFromProvider(registration, target, uri, modes);
            }
            @Override public void revokeUriPermission(Uri uri, int modes) {
                mGrants.revokeFromProvider(registration, uri, modes);
            }
            @Override public void revokeUriPermission(String target, Uri uri, int modes) {
                mGrants.revokeFromProvider(registration, target, uri, modes);
            }
        }, mInfo);
    }

    @Override public boolean onCreate() { return true; }

    private void authenticate(android.content.AttributionSource source) {
        if (mCallers.isSystem()) return;
        if (source == null || source.getUid() != mCallers.callerUid()) {
            throw new SecurityException("Document attribution must identify its Binder caller");
        }
        mCallers.requirePackage(source.getPackageName());
    }

    @Override protected int enforceReadPermissionInner(Uri uri, android.content.AttributionSource source) {
        authenticate(source);
        return super.enforceReadPermissionInner(uri, source);
    }

    @Override protected int enforceWritePermissionInner(Uri uri, android.content.AttributionSource source) {
        authenticate(source);
        return super.enforceWritePermissionInner(uri, source);
    }

    static File file(String documentId) throws FileNotFoundException {
        return canonicalFile(PortableContext.documentPath(documentId));
    }

    static String id(File file) { return PortableContext.documentId(file.getPath()); }

    /** Internal path lookup, never an application-supplied document ID. */
    static File canonicalFile(String documentId) throws FileNotFoundException {
        if (documentId == null || !documentId.startsWith("/")) {
            throw new FileNotFoundException("Document ID is not an absolute guest path");
        }
        File file = DesktopFiles.file(documentId);
        try {
            // A grant must not start naming another object after a symlink or
            // reparse-point substitution. Canonicalize before issuing a grant.
            if (!documentId.equals(file.getCanonicalPath())
                    || !(file.isFile() || file.isDirectory())) {
                throw new FileNotFoundException("Document is absent or is not a canonical file");
            }
            return file;
        } catch (IOException error) { throw missing("Cannot resolve document", error); }
    }

    static File selectedFile(String nativePath) throws FileNotFoundException {
        if (nativePath == null || nativePath.isEmpty()) throw new FileNotFoundException("No selection");
        try {
            String path = DesktopFiles.fromSelection(nativePath);
            if (!new File(path).isAbsolute()) throw new FileNotFoundException("Relative selection");
            return canonicalFile(DesktopFiles.file(path).getCanonicalPath());
        } catch (IOException | IllegalArgumentException error) { throw missing("Invalid selection", error); }
    }

    static String mimeType(File file) {
        if (file.isDirectory()) return Document.MIME_TYPE_DIR;
        String name = file.getName();
        int dot = name.lastIndexOf('.');
        String type = dot < 0 ? null : libcore.content.type.MimeMap.getDefault()
                .guessMimeTypeFromExtension(name.substring(dot + 1).toLowerCase(Locale.ROOT));
        return type != null ? type : "application/octet-stream";
    }

    static int documentFlags(File file) {
        if (!(file.isFile() || file.isDirectory())) return 0;
        int flags = 0;
        if (file.isDirectory()) {
            if (file.canWrite()) flags |= Document.FLAG_DIR_SUPPORTS_CREATE;
            if (DocumentPicker.isBlockedTreeRoot(file)) flags |= Document.FLAG_DIR_BLOCKS_OPEN_DOCUMENT_TREE;
        } else if (file.canWrite()) flags |= Document.FLAG_SUPPORTS_WRITE;
        File parent = file.getParentFile();
        if (!isFilesystemRoot(file) && file.canWrite()
                && parent != null && parent.isDirectory() && parent.canWrite()) {
            flags |= Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME;
        }
        return flags;
    }

    static boolean isFilesystemRoot(File file) {
        return file.getParentFile() == null || file.getPath().matches("/mnt/[A-Za-z]")
                || file.getPath().matches("/mnt/unc/[^/]+/[^/]+");
    }

    private static void row(MatrixCursor result, File file) {
        row(result, file, id(file));
    }

    private static void row(MatrixCursor result, File file, String documentId) {
        MatrixCursor.RowBuilder row = result.newRow();
        for (String column : result.getColumnNames()) {
            switch (column) {
                case Document.COLUMN_DOCUMENT_ID: row.add(documentId); break;
                case Document.COLUMN_DISPLAY_NAME:
                    row.add(file.getName().isEmpty() ? file.getPath() : file.getName()); break;
                case Document.COLUMN_MIME_TYPE: row.add(mimeType(file)); break;
                case Document.COLUMN_FLAGS: row.add(documentFlags(file)); break;
                case Document.COLUMN_SIZE: row.add(file.isFile() ? file.length() : null); break;
                case Document.COLUMN_LAST_MODIFIED: row.add(file.lastModified()); break;
                default: row.add(null);
            }
        }
    }

    @Override public Cursor queryRoots(String[] projection) throws FileNotFoundException {
        MatrixCursor result = new MatrixCursor(projection == null ? ROOT_COLUMNS : projection);
        File root = canonicalFile("/");
        if (!root.isDirectory() || !root.canRead()) return result;
        MatrixCursor.RowBuilder row = result.newRow();
        for (String column : result.getColumnNames()) {
            switch (column) {
                case Root.COLUMN_ROOT_ID: row.add(ROOT_ID); break;
                // This aggregate root includes network mounts; locality is a
                // property of each resolved selection, not of the whole root.
                case Root.COLUMN_FLAGS: row.add(Root.FLAG_SUPPORTS_IS_CHILD
                        | (root.canWrite() ? Root.FLAG_SUPPORTS_CREATE : 0)); break;
                case Root.COLUMN_TITLE: row.add("Windows files"); break;
                case Root.COLUMN_DOCUMENT_ID: row.add(id(root)); break;
                // The guest root also contains mounts; it is not a single volume.
                case Root.COLUMN_AVAILABLE_BYTES: case Root.COLUMN_CAPACITY_BYTES: row.add(null); break;
                case Root.COLUMN_MIME_TYPES: row.add("*/*"); break;
                default: row.add(null);
            }
        }
        return result;
    }

    @Override public Cursor queryDocument(String documentId, String[] projection)
            throws FileNotFoundException {
        MatrixCursor result = new MatrixCursor(projection == null ? DOCUMENT_COLUMNS : projection);
        row(result, file(documentId), documentId);
        return result;
    }

    /**
     * The directory's subscription and all cursors sharing it. Guarded by mChildQueries.
     * Cursors are held weakly: one an app never closes is collected, and its cleaner
     * retires the subscription it kept.
     */
    private final class DirectoryQueries {
        final Set<ChildrenCursor> cursors = java.util.Collections.newSetFromMap(new java.util.WeakHashMap<>());
        WatchKey key;
        String remoteStamp;
        java.util.concurrent.ScheduledFuture<?> remoteWatch;
    }

    private static final class CursorCleaner {
        static final java.lang.ref.Cleaner CLEANER = java.lang.ref.Cleaner.create();
    }

    /** Retires a directory's subscription once no live cursor uses it. */
    private void retireUnusedDirectory(String parentId) {
        synchronized (mChildQueries) {
            DirectoryQueries queries = mChildQueries.get(parentId);
            if (queries == null || !queries.cursors.isEmpty()) return;
            mChildQueries.remove(parentId);
            if (queries.remoteWatch != null) queries.remoteWatch.cancel(false);
            if (queries.key != null) {
                Set<DirectoryQueries> directories = mChildWatchKeys.get(queries.key);
                if (directories != null) {
                    directories.remove(queries);
                    if (directories.isEmpty()) {
                        mChildWatchKeys.remove(queries.key);
                        queries.key.cancel();
                    }
                }
                if (mChildWatchKeys.isEmpty()) closeWatchServiceLocked();
            }
        }
    }

    private final class ChildrenCursor extends MatrixCursor {
        private final String parentId;
        private final java.lang.ref.Cleaner.Cleanable cleanup;

        ChildrenCursor(File parent, String[] projection) {
            super(projection);
            parentId = parent.getPath();
            Uri uri = DocumentsContract.buildChildDocumentsUri(AUTHORITY, id(parent));
            // The directory subscription delivers each change directly to its active cursors.
            // No self observer is registered, so the resolver notification for the same
            // change (dispatchChildrenChanged) does not reach this cursor a second time.
            setNotificationUris(getContext().getContentResolver(), List.of(uri),
                    getContext().getUserId(), false);
            synchronized (mChildQueries) {
                DirectoryQueries queries = mChildQueries.computeIfAbsent(parentId, path -> new DirectoryQueries());
                queries.cursors.add(this);
                if (DesktopFiles.enabled()) {
                    if (queries.remoteWatch == null) watchDesktopDirectory(parent, queries);
                } else if (queries.key == null) watchDirectoryLocked(parent.toPath(), queries);
            }
            // The action must not capture this cursor (an inner-class call would, through
            // its outer reference), or the cursor could never become unreachable.
            String directory = parentId;
            DocumentsStorageProvider provider = DocumentsStorageProvider.this;
            cleanup = CursorCleaner.CLEANER.register(this, () -> provider.retireUnusedDirectory(directory));
        }

        @Override public void close() {
            synchronized (mChildQueries) {
                DirectoryQueries queries = mChildQueries.get(parentId);
                if (queries != null) queries.cursors.remove(this);
            }
            cleanup.clean();
            super.close();
        }

        void childrenChanged() {
            if (!isClosed()) onChange(false);
        }

        String parentId() { return parentId; }
    }

    private final java.util.concurrent.ScheduledExecutorService mDesktopWatcher =
            java.util.concurrent.Executors.newSingleThreadScheduledExecutor(task -> {
                Thread worker = new Thread(task, "desktop-document-changes"); worker.setDaemon(true); return worker;
            });
    private static String desktopStamp(File directory) {
        File[] children = directory.listFiles();
        if (children == null) return "unavailable";
        java.util.Arrays.sort(children, java.util.Comparator.comparing(File::getPath));
        StringBuilder result = new StringBuilder();
        for (File child : children) result.append(child.getPath()).append('\0').append(child.lastModified())
                .append(':').append(child.length()).append('\n');
        return result.toString();
    }
    private void watchDesktopDirectory(File parent, DirectoryQueries queries) {
        queries.remoteStamp = desktopStamp(parent);
        queries.remoteWatch = mDesktopWatcher.scheduleWithFixedDelay(() -> {
            String next;
            try { next = desktopStamp(parent); } catch (RuntimeException unavailable) { next = "unavailable"; }
            boolean changed;
            synchronized (mChildQueries) {
                if (mChildQueries.get(parent.getPath()) != queries || queries.cursors.isEmpty()) return;
                changed = !java.util.Objects.equals(next, queries.remoteStamp); queries.remoteStamp = next;
            }
            if (changed) notifyChildrenChanged(parent.getPath(), false);
        }, 1, 1, java.util.concurrent.TimeUnit.SECONDS);
    }

    private void watchDirectoryLocked(Path directory, DirectoryQueries queries) {
        try {
            if (mChildWatchService == null) {
                WatchService watcher = directory.getFileSystem().newWatchService();
                Thread worker = new Thread(() -> readDirectoryChanges(watcher), "documents-watch");
                worker.setDaemon(true);
                mChildWatchService = watcher;
                worker.start();
            }
            queries.key = directory.register(mChildWatchService, StandardWatchEventKinds.ENTRY_CREATE,
                    StandardWatchEventKinds.ENTRY_DELETE, StandardWatchEventKinds.ENTRY_MODIFY);
            mChildWatchKeys.computeIfAbsent(queries.key, key -> new HashSet<>()).add(queries);
        } catch (IOException | UnsupportedOperationException | SecurityException unavailable) {
            // Some directories (including virtual roots) cannot be watched. The
            // provider can still list them and report its own completed operations.
            if (mChildWatchKeys.isEmpty()) closeWatchServiceLocked();
        }
    }

    private void closeWatchServiceLocked() {
        WatchService watcher = mChildWatchService;
        mChildWatchService = null;
        if (watcher != null) {
            try { watcher.close(); }
            catch (IOException error) { Log.w("DocumentsStorageProvider", "Cannot close directory watcher"); }
        }
    }

    private void readDirectoryChanges(WatchService watcher) {
        try {
            while (true) {
                WatchKey key = watcher.take();
                boolean changed = !key.pollEvents().isEmpty();
                boolean valid = key.reset();
                List<ChildrenCursor> snapshot = new ArrayList<>();
                synchronized (mChildQueries) {
                    Set<DirectoryQueries> directories = mChildWatchKeys.get(key);
                    if (directories == null) continue;
                    if (changed || !valid) {
                        for (DirectoryQueries directory : directories) snapshot.addAll(directory.cursors);
                    }
                    if (!valid) {
                        mChildWatchKeys.remove(key);
                        for (DirectoryQueries directory : directories) directory.key = null;
                        if (mChildWatchKeys.isEmpty()) closeWatchServiceLocked();
                    }
                }
                dispatchChildrenChanged(snapshot, null);
            }
        } catch (ClosedWatchServiceException closed) {
            // The last watched directory was retired.
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        } finally {
            synchronized (mChildQueries) {
                if (mChildWatchService == watcher) {
                    for (DirectoryQueries directory : mChildQueries.values()) directory.key = null;
                    mChildWatchKeys.clear();
                    closeWatchServiceLocked();
                }
            }
        }
    }

    private void notifyChildrenChanged(String parentId, boolean onlyUnwatched) {
        List<ChildrenCursor> snapshot;
        synchronized (mChildQueries) {
            DirectoryQueries queries = mChildQueries.get(parentId);
            // A live directory watch reports this change itself, to cursors and resolver alike.
            if (queries != null && onlyUnwatched && queries.key != null && queries.key.isValid()) return;
            snapshot = queries == null ? List.of() : List.copyOf(queries.cursors);
        }
        dispatchChildrenChanged(snapshot, parentId);
    }

    /**
     * Notifies the open child cursors directly, then every ContentResolver observer of the
     * changed directories' child-documents URIs (DocumentsProvider's notifyChange contract).
     */
    private void dispatchChildrenChanged(List<ChildrenCursor> snapshot, String changedParent) {
        Set<String> parents = new java.util.LinkedHashSet<>();
        if (changedParent != null) parents.add(changedParent);
        for (ChildrenCursor cursor : snapshot) parents.add(cursor.parentId());
        if (parents.isEmpty()) return;
        long token = Binder.clearCallingIdentity();
        try {
            for (ChildrenCursor cursor : snapshot) {
                try {
                    cursor.childrenChanged();
                } catch (RuntimeException error) {
                    // Observer failure cannot undo a committed filesystem operation.
                    Log.w("DocumentsStorageProvider", "Document observer callback failed");
                }
            }
            android.content.Context context = getContext();
            android.content.ContentResolver resolver = context == null ? null : context.getContentResolver();
            if (resolver == null) return;
            for (String parent : parents) {
                try {
                    resolver.notifyChange(DocumentsContract.buildChildDocumentsUri(AUTHORITY,
                            PortableContext.documentId(parent)), null, 0);
                    if (PortableContext.current() != null && PortableContext.acceptsLegacy())
                        resolver.notifyChange(DocumentsContract.buildChildDocumentsUri(AUTHORITY, parent), null, 0);
                } catch (RuntimeException error) {
                    Log.w("DocumentsStorageProvider", "Document change notification failed");
                }
            }
        } finally {
            Binder.restoreCallingIdentity(token);
        }
    }

    @Override public Cursor queryChildDocuments(String parentId, String[] projection, String sortOrder)
            throws FileNotFoundException {
        File parent = file(parentId);
        if (!parent.isDirectory()) throw new FileNotFoundException("Document is not a directory");
        String[] columns = projection == null ? DOCUMENT_COLUMNS : projection;
        if (DocumentPicker.blockedAndroidDirectory(parent)) return new MatrixCursor(columns);
        ChildrenCursor result = new ChildrenCursor(parent, columns);
        try {
            File[] children = parent.listFiles();
            if (children == null) throw new FileNotFoundException("Cannot list document children");
            for (File child : children) {
                if (DocumentPicker.blockedAndroidDirectory(child)) continue;
                try { row(result, canonicalFile(child.getAbsolutePath())); }
                catch (FileNotFoundException absentOrLink) { /* Never fabricate a disappearing child. */ }
            }
            return result;
        } catch (FileNotFoundException | RuntimeException failure) {
            result.close();
            throw failure;
        }
    }

    @Override public boolean isChildDocument(String parentId, String childId) {
        try {
            Path parent = file(parentId).toPath(), child = file(childId).toPath();
            return !parent.equals(child) && child.startsWith(parent);
        } catch (FileNotFoundException absent) { return false; }
    }

    @Override public DocumentsContract.Path findDocumentPath(String parentId, String childId)
            throws FileNotFoundException {
        File child = file(childId), parent = parentId == null ? canonicalFile("/") : file(parentId);
        if (!child.equals(parent) && !child.toPath().startsWith(parent.toPath())) {
            throw new FileNotFoundException("Document is outside the requested root");
        }
        List<String> path = new ArrayList<>();
        boolean legacyIds = (parentId != null ? parentId : childId).startsWith("/");
        for (File current = child; current != null; current = current.getParentFile()) {
            path.add(0, legacyIds ? current.getPath() : id(current));
            if (current.equals(parent)) break;
        }
        return new DocumentsContract.Path(parentId == null ? ROOT_ID : null, path);
    }

    @Override public ParcelFileDescriptor openDocument(String documentId, String mode,
            CancellationSignal signal) throws FileNotFoundException {
        if (signal != null) signal.throwIfCanceled();
        File file = file(documentId);
        if (!file.isFile()) throw new FileNotFoundException("Only regular documents can be opened");
        int parsed = ParcelFileDescriptor.parseMode(mode);
        // A document disappearing after lookup must not be silently recreated.
        if (DesktopFiles.enabled()) {
            try { return ParcelFileDescriptor.adoptFd(DesktopFiles.open(file, parsed & ~ParcelFileDescriptor.MODE_CREATE)); }
            catch (IOException failure) { throw missing("Cannot open desktop document", failure); }
        }
        return ParcelFileDescriptor.open(file, parsed & ~ParcelFileDescriptor.MODE_CREATE);
    }

    private static void displayName(String name) {
        if (name == null || name.isEmpty() || name.equals(".") || name.equals("..")
                || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0) {
            throw new IllegalArgumentException("Invalid document display name");
        }
    }

    @Override public String createDocument(String parentId, String mimeType, String name)
            throws FileNotFoundException {
        displayName(name);
        if (mimeType == null || mimeType.isEmpty()) throw new IllegalArgumentException("Missing MIME type");
        File parent = file(parentId);
        if (!parent.isDirectory() || !parent.canWrite()) throw new FileNotFoundException("Parent is not writable");
        // Android chooses MIME extensions and collision names. Atomic creation
        // closes the final name-allocation race and never truncates an existing file.
        for (int attempt = 0; attempt < 32; attempt++) {
            File target = DesktopFiles.collision(FileUtils.buildUniqueFile(parent, mimeType, FileUtils.buildValidFatFilename(name)), attempt);
            try {
                DesktopFiles.create(target, Document.MIME_TYPE_DIR.equals(mimeType));
                String createdId = id(canonicalFile(target.getCanonicalPath()));
                notifyChildrenChanged(parent.getPath(), true);
                return createdId;
            } catch (java.nio.file.FileAlreadyExistsException collision) {
                // Another creator won; choose another Android unique name.
            } catch (IOException error) { throw missing("Cannot create document", error); }
        }
        throw new FileNotFoundException("Cannot allocate an unused document name");
    }

    @Override public String renameDocument(String documentId, String name) throws FileNotFoundException {
        displayName(name);
        File source = file(documentId), parent = source.getParentFile();
        if (isFilesystemRoot(source)) throw new FileNotFoundException("Cannot rename a volume root");
        File target = DesktopFiles.file(new File(parent, FileUtils.buildValidFatFilename(name)).getPath());
        if (source.equals(target)) return null;
        try {
            DesktopFiles.move(source, target); // No REPLACE_EXISTING.
            File renamed = canonicalFile(target.getCanonicalPath());
            notifyChildrenChanged(parent.getPath(), true);
            if (renamed.isDirectory()) notifyChildrenChanged(source.getPath(), false);
            return id(renamed);
        } catch (IOException error) { throw missing("Cannot rename document", error); }
    }

    @Override public void deleteDocument(String documentId) throws FileNotFoundException {
        File file = file(documentId);
        if (isFilesystemRoot(file)) throw new FileNotFoundException("Cannot delete a volume root");
        Set<String> changedDirectories = new HashSet<>();
        try { deleteTree(file, changedDirectories); }
        catch (IOException error) { throw missing("Cannot delete document", error); }
        finally { changedDirectories.forEach(parent -> notifyChildrenChanged(parent, true)); }
    }

    private void deleteTree(File file, Set<String> changedDirectories) throws IOException {
        file = canonicalFile(file.getPath()); // Refuse symlinks/reparse aliases outside the tree.
        if (file.isDirectory()) {
            File[] children = file.listFiles();
            if (children == null) throw new IOException("Cannot list directory for deletion");
            for (File child : children) {
                deleteTree(child, changedDirectories);
                // DocumentsProvider retires the requested document after return;
                // retire each side-effect deletion now, even if a later delete fails.
                revokeDocumentPermission(id(child));
                if (PortableContext.current() != null && PortableContext.acceptsLegacy())
                    revokeDocumentPermission(child.getPath());
            }
        }
        DesktopFiles.delete(file);
        if (file.getParent() != null) changedDirectories.add(file.getParent());
    }

    private static FileNotFoundException missing(String message, Exception error) {
        FileNotFoundException failure = new FileNotFoundException(message + ": " + error.getMessage());
        failure.initCause(error); return failure;
    }
}
