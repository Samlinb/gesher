/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package com.gesher.server;

import android.content.pm.PermissionGroupInfo;
import android.content.pm.PermissionInfo;
import android.content.res.AssetManager;
import android.content.res.XmlResourceParser;
import android.os.Bundle;
import com.android.internal.pm.pkg.component.ParsedPermission;
import com.android.internal.pm.pkg.component.ParsedPermissionGroup;
import org.xmlpull.v1.XmlPullParser;
import java.util.LinkedHashMap;
import java.util.Map;

/** Permission definitions, without parsing framework-res as an installable application. */
final class PermissionCatalog {
    private static final String ANDROID = "http://schemas.android.com/apk/res/android";
    private final PackageManagerService mPm;
    private final Map<String, PermissionInfo> mFramework = new LinkedHashMap<>();
    private final Map<String, PermissionGroupInfo> mGroups = new LinkedHashMap<>();
    private final java.util.Set<String> mProtectedBroadcasts = new java.util.LinkedHashSet<>();
    private boolean mLoaded;
    private boolean mFrameworkRead;

    PermissionCatalog(PackageManagerService pm) { mPm = pm; }

    private synchronized void load() {
        if (mLoaded) return;
        String root = System.getenv("ANDROID_ROOT");
        String path = (root == null ? "/system" : root) + "/framework/framework-res.apk";
        // PackageParser2 on framework-res references optional framework classes that
        // are not in Gesher. The binary XML reader needs only the already loaded assets.
        try (AssetManager assets = new AssetManager()) {
            int cookie = assets.addAssetPath(path);
            if (cookie == 0) throw new java.io.IOException("framework assets unavailable");
            try (XmlResourceParser xml = assets.openXmlResourceParser(cookie, "AndroidManifest.xml")) {
                for (int event; (event = xml.next()) != XmlPullParser.END_DOCUMENT;) {
                    if (event != XmlPullParser.START_TAG) continue;
                    String name = xml.getAttributeValue(ANDROID, "name");
                    if (name == null) continue;
                    if ("protected-broadcast".equals(xml.getName())) {
                        mProtectedBroadcasts.add(name);
                    } else if ("permission".equals(xml.getName())) {
                        PermissionInfo info = new PermissionInfo(
                                xml.getAttributeValue(ANDROID, "backgroundPermission"));
                        info.name = name;
                        info.packageName = "android";
                        info.protectionLevel = xml.getAttributeIntValue(ANDROID, "protectionLevel", 0);
                        info.flags = xml.getAttributeIntValue(ANDROID, "permissionFlags", 0);
                        info.group = xml.getAttributeValue(ANDROID, "permissionGroup");
                        info.icon = xml.getAttributeResourceValue(ANDROID, "icon", 0);
                        info.logo = xml.getAttributeResourceValue(ANDROID, "logo", 0);
                        info.banner = xml.getAttributeResourceValue(ANDROID, "banner", 0);
                        info.labelRes = xml.getAttributeResourceValue(ANDROID, "label", 0);
                        if (info.labelRes == 0) info.nonLocalizedLabel = nonLocalizedLabel(xml);
                        info.descriptionRes = xml.getAttributeResourceValue(ANDROID, "description", 0);
                        info.requestRes = xml.getAttributeResourceValue(ANDROID, "request", 0);
                        mFramework.put(name, info);
                    } else if ("permission-group".equals(xml.getName())) {
                        int requestDetailRes = xml.getAttributeResourceValue(ANDROID, "requestDetail", 0);
                        int backgroundRequestRes = xml.getAttributeResourceValue(ANDROID, "backgroundRequest", 0);
                        int backgroundRequestDetailRes = xml.getAttributeResourceValue(
                                ANDROID, "backgroundRequestDetail", 0);
                        PermissionGroupInfo info = new PermissionGroupInfo(
                                requestDetailRes, backgroundRequestRes, backgroundRequestDetailRes);
                        info.name = name;
                        info.packageName = "android";
                        info.icon = xml.getAttributeResourceValue(ANDROID, "icon", 0);
                        info.logo = xml.getAttributeResourceValue(ANDROID, "logo", 0);
                        info.banner = xml.getAttributeResourceValue(ANDROID, "banner", 0);
                        info.labelRes = xml.getAttributeResourceValue(ANDROID, "label", 0);
                        if (info.labelRes == 0) info.nonLocalizedLabel = nonLocalizedLabel(xml);
                        info.descriptionRes = xml.getAttributeResourceValue(ANDROID, "description", 0);
                        info.priority = xml.getAttributeIntValue(ANDROID, "priority", 0);
                        info.flags = xml.getAttributeIntValue(ANDROID, "permissionGroupFlags", 0);
                        info.requestRes = xml.getAttributeResourceValue(ANDROID, "request", 0);
                        mGroups.put(name, info);
                    }
                }
            }
            mFrameworkRead = true;
        } catch (Exception | LinkageError e) {
            // Fail closed for unknown definitions; never turn a parse failure into grants.
            SystemServer.log("permissions: framework metadata unavailable: " + e);
        }
        PermissionInfo fake = new PermissionInfo();
        fake.name = GmsSignatureSpoofing.PERMISSION_FAKE_PACKAGE_SIGNATURE;
        fake.packageName = "android";
        fake.protectionLevel = PermissionInfo.PROTECTION_SIGNATURE;
        mFramework.put(fake.name, fake);
        if (!mFramework.containsKey("android.permission.SCHEDULE_EXACT_ALARM")) {
            PermissionInfo sea = new PermissionInfo();
            sea.name = "android.permission.SCHEDULE_EXACT_ALARM";
            sea.packageName = "android";
            sea.protectionLevel = PermissionInfo.PROTECTION_SIGNATURE
                    | PermissionInfo.PROTECTION_FLAG_PRIVILEGED | PermissionInfo.PROTECTION_FLAG_APPOP;
            mFramework.put(sea.name, sea);
        }
        if (!mFramework.containsKey("android.permission.USE_EXACT_ALARM")) {
            PermissionInfo uea = new PermissionInfo();
            uea.name = "android.permission.USE_EXACT_ALARM";
            uea.packageName = "android";
            uea.protectionLevel = PermissionInfo.PROTECTION_NORMAL;
            mFramework.put(uea.name, uea);
        }
        mProtectedBroadcasts.add(android.app.AlarmManager.ACTION_SCHEDULE_EXACT_ALARM_PERMISSION_STATE_CHANGED);
        mLoaded = true;
    }

    private static String nonLocalizedLabel(XmlResourceParser xml) {
        String label = xml.getAttributeValue(ANDROID, "label");
        return label != null && !label.startsWith("@") && !label.startsWith("?") ? label : null;
    }

    /**
     * A private copy of a parsed component's meta-data. Parsed components report
     * Bundle.EMPTY when the manifest has none; PackageInfoUtils coerces that to
     * null, as PackageItemInfo.metaData was before the parsed-component API.
     */
    private static Bundle metaData(Bundle parsed) {
        return parsed == null || parsed.isEmpty() ? null : new Bundle(parsed);
    }

    private static PermissionInfo copyPermission(PermissionInfo info) {
        PermissionInfo copy = new PermissionInfo(info);
        if (copy.metaData != null) copy.metaData = new Bundle(copy.metaData);
        return copy;
    }

    private static PermissionGroupInfo copyGroup(PermissionGroupInfo info) {
        PermissionGroupInfo copy = new PermissionGroupInfo(info);
        if (copy.metaData != null) copy.metaData = new Bundle(copy.metaData);
        return copy;
    }

    PermissionInfo get(String name) {
        return get(name, null);
    }

    PermissionInfo get(String name, ApkPackage scoped) {
        load();
        PermissionInfo framework = mFramework.get(name);
        if (framework != null) return copyPermission(framework);
        // Framework permission names cannot be replaced by an APK declaration.
        if (name == null || name.startsWith("android.permission.")) return null;
        PermissionInfo declared = (scoped == null ? declarations() : declarations(scoped))
                .permissions.get(name);
        return declared == null ? null : copyPermission(declared);
    }

    boolean isProtectedBroadcast(String name) {
        return name != null && (isPlatformPrefix(name) || isDeclaredProtectedBroadcast(name));
    }

    /**
     * Manifest declarations only, without PackageManagerService's prefixes: Android's
     * AppsFilterImpl reads the declared set for package visibility.
     */
    boolean isDeclaredProtectedBroadcast(String name) {
        load();
        // A failed framework catalog must not authorize an unknown sender.
        return name != null && (!mFrameworkRead || mProtectedBroadcasts.contains(name));
    }

    /** Positive catalog evidence, for exemptions that must not be granted on load failure. */
    boolean isKnownProtectedBroadcast(String name) {
        load();
        return name != null && (isPlatformPrefix(name)
                || mFrameworkRead && mProtectedBroadcasts.contains(name));
    }

    /** Android 16 PackageManagerService.isProtectedBroadcast: prefixes outside any manifest. */
    private static boolean isPlatformPrefix(String name) {
        return name.startsWith("android.net.netmon.lingerExpired")
                || name.startsWith("com.android.server.sip.SipWakeupTimer")
                || name.startsWith("com.android.internal.telephony.data-reconnect")
                || name.startsWith("android.net.netmon.launchCaptivePortalApp");
    }

    Map<String, PermissionInfo> permissions() {
        load();
        Map<String, PermissionInfo> result = new LinkedHashMap<>();
        for (PermissionInfo info : mFramework.values()) {
            result.put(info.name, copyPermission(info));
        }
        for (PermissionInfo info : declarations().permissions.values()) {
            result.put(info.name, copyPermission(info));
        }
        return result;
    }

    /** Application declarations of one immutable published package map. */
    private record Declarations(
            Map<String, ApkPackage> packages,
            Map<String, PermissionInfo> permissions,
            Map<String, PermissionGroupInfo> groups) { }
    // Keyed by PM's published map object, like PermissionPolicy's UID index: a
    // replacement, removal or rollback publishes another map. The entries are
    // private and only copies leave this class.
    private volatile Declarations mDeclarations;
    private volatile ScopedDeclarations mScopedDeclarations;
    private record ScopedDeclarations(Map<String, ApkPackage> packages, ApkPackage code,
            Declarations declarations) { }

    /** Do not retain a removed generation's declarations until the next query. */
    void invalidateDeclarations() { mDeclarations = null; mScopedDeclarations = null; }

    private Declarations declarations() {
        Map<String, ApkPackage> packages = mPm.packageSnapshot();
        Declarations current = mDeclarations;
        if (current != null && current.packages == packages) return current;
        current = buildDeclarations(packages);
        mDeclarations = current;
        return current;
    }

    private Declarations declarations(ApkPackage scoped) {
        Map<String, ApkPackage> packages = mPm.packageSnapshot();
        ScopedDeclarations current = mScopedDeclarations;
        if (current != null && current.packages == packages && current.code == scoped) {
            return current.declarations;
        }
        Map<String, ApkPackage> overlay = new LinkedHashMap<>(packages);
        overlay.put(scoped.packageName, scoped);
        Declarations result = buildDeclarations(java.util.Collections.unmodifiableMap(overlay));
        mScopedDeclarations = new ScopedDeclarations(packages, scoped, result);
        return result;
    }

    private Declarations buildDeclarations(Map<String, ApkPackage> packages) {
        Map<String, PermissionInfo> result = new LinkedHashMap<>();
        Map<String, ApkPackage> owners = new java.util.HashMap<>();
        java.util.Set<String> conflicts = new java.util.HashSet<>();
        Map<String, PermissionGroupInfo> groupResult = new LinkedHashMap<>();
        Map<String, ApkPackage> groupOwners = new java.util.HashMap<>();
        java.util.Set<String> groupConflicts = new java.util.HashSet<>();
        for (ApkPackage pkg : packages.values()) {
            for (ParsedPermission permission : pkg.parsed.getPermissions()) {
                String name = permission.getName();
                // Neither a platform definition nor its reserved namespace may be
                // replaced by an application's declaration.
                if (name == null || mFramework.containsKey(name)
                        || name.startsWith("android.permission.") || conflicts.contains(name)) continue;
                ApkPackage owner = owners.get(name);
                // A package cannot acquire another app's signature permission by
                // declaring the same permission name first. Conflicts fail closed.
                if (owner != null && !pkg.signaturesMatch(owner)) {
                    result.remove(name);
                    conflicts.add(name);
                    continue;
                }
                owners.put(name, pkg);
                // Same-signer duplicates take the last declaration, with the first
                // declaration's position in the catalogue unchanged.
                result.put(name, declaredPermission(pkg, permission));
            }
            for (ParsedPermissionGroup group : pkg.parsed.getPermissionGroups()) {
                String name = group.getName();
                if (name == null || mGroups.containsKey(name)
                        || name.startsWith("android.permission-group.")
                        || groupConflicts.contains(name)) continue;
                ApkPackage owner = groupOwners.get(name);
                if (owner != null && !pkg.signaturesMatch(owner)) {
                    groupResult.remove(name);
                    groupConflicts.add(name);
                    continue;
                }
                groupOwners.put(name, pkg);
                groupResult.put(name, declaredPermissionGroup(pkg, group));
            }
        }
        return new Declarations(packages, result, groupResult);
    }

    private static PermissionInfo declaredPermission(ApkPackage pkg, ParsedPermission parsed) {
        PermissionInfo info = new PermissionInfo(parsed.getBackgroundPermission());
        info.name = parsed.getName();
        info.packageName = pkg.packageName;
        info.protectionLevel = parsed.getProtectionLevel();
        info.flags = parsed.getFlags();
        info.group = parsed.getGroup();
        info.icon = parsed.getIcon();
        info.logo = parsed.getLogo();
        info.banner = parsed.getBanner();
        info.labelRes = parsed.getLabelRes();
        info.nonLocalizedLabel = parsed.getNonLocalizedLabel();
        info.descriptionRes = parsed.getDescriptionRes();
        info.requestRes = parsed.getRequestRes();
        info.metaData = metaData(parsed.getMetaData());
        return info;
    }

    private static PermissionGroupInfo declaredPermissionGroup(ApkPackage pkg, ParsedPermissionGroup parsed) {
        PermissionGroupInfo info = new PermissionGroupInfo(
                parsed.getRequestDetailRes(),
                parsed.getBackgroundRequestRes(),
                parsed.getBackgroundRequestDetailRes());
        info.name = parsed.getName();
        info.packageName = pkg.packageName;
        info.icon = parsed.getIcon();
        info.logo = parsed.getLogo();
        info.banner = parsed.getBanner();
        info.labelRes = parsed.getLabelRes();
        info.nonLocalizedLabel = parsed.getNonLocalizedLabel();
        info.descriptionRes = parsed.getDescriptionRes();
        info.priority = parsed.getPriority();
        info.flags = parsed.getFlags();
        info.requestRes = parsed.getRequestRes();
        info.metaData = metaData(parsed.getMetaData());
        return info;
    }

    PermissionGroupInfo getGroup(String name) {
        load();
        PermissionGroupInfo framework = mGroups.get(name);
        if (framework != null) return copyGroup(framework);
        // Framework permission-group names cannot be replaced by an APK declaration.
        if (name == null || name.startsWith("android.permission-group.")) return null;
        PermissionGroupInfo declared = declarations().groups.get(name);
        return declared == null ? null : copyGroup(declared);
    }

    Map<String, PermissionGroupInfo> groups() {
        load();
        Map<String, PermissionGroupInfo> result = new LinkedHashMap<>();
        for (PermissionGroupInfo info : mGroups.values()) {
            result.put(info.name, copyGroup(info));
        }
        for (PermissionGroupInfo info : declarations().groups.values()) {
            result.put(info.name, copyGroup(info));
        }
        return result;
    }
}
