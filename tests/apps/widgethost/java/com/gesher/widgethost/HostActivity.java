/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.widgethost;

import android.app.Activity;
import android.appwidget.AppWidgetHost;
import android.appwidget.AppWidgetHostView;
import android.appwidget.AppWidgetManager;
import android.appwidget.AppWidgetProviderInfo;
import android.content.ComponentName;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.graphics.Rect;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.util.SizeF;
import android.util.TypedValue;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AbsListView;
import android.widget.Adapter;
import android.widget.FrameLayout;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.List;
import java.util.function.BooleanSupplier;

/**
 * Hosts widgetapp's CounterProvider and ConfiguredProvider widgets and checks, step by
 * step, what an AppWidgetHost sees on the device: providers parsed from the provider's
 * resources, the bind, the provider's RemoteViews applied here, the size reported back,
 * a click PendingIntent, collection items and their fill-in intents, a partial update, a
 * data change, the configuration activity and removal.
 */
public final class HostActivity extends Activity {
    private static final String PROVIDER_PACKAGE = "com.gesher.widgetapp";
    private static final int HOST_ID = 7;
    private static final int REQUEST_CONFIGURE = 11;
    private static final long STEP_TIMEOUT_MS = 60_000;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private AppWidgetManager mManager;
    private AppWidgetHost mHost;
    private FrameLayout mContent;
    private AppWidgetHostView mView;
    private int mId;
    private int mConfiguredId;
    private int mExpectedWidth;
    private int mExpectedHeight;
    private AppWidgetProviderInfo mCounter;
    private AppWidgetProviderInfo mConfigured;

    private static void report(String message) {
        System.out.println("widgethost: " + message);
        System.out.flush();
        Log.i("widgethost", message);
    }

    private void fail(String message) {
        report("FAILED " + message);
        cleanUp();
        finish();
    }

    private int dp(float value) {
        return Math.round(TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value,
                getResources().getDisplayMetrics()));
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        mContent = new FrameLayout(this);
        setContentView(mContent);
        mManager = AppWidgetManager.getInstance(this);
        if (mManager == null) {
            fail("no AppWidgetManager");
            return;
        }
        mHandler.post(this::publicApkResources);
    }

    private void publicApkResources() {
        try {
            // Consume the supplied object, not the String overload that makes
            // another getApplicationInfo query. Public APK reads must work
            // before widget discovery or binding establishes any relationship.
            ApplicationInfo supplied = getPackageManager().getPackageInfo(PROVIDER_PACKAGE, 0).applicationInfo;
            if (supplied == null || supplied.uid == android.os.Process.myUid() || supplied.labelRes == 0
                    || !PROVIDER_PACKAGE.equals(supplied.packageName)) {
                fail("foreign public APK ApplicationInfo");
                return;
            }
            String label = getPackageManager().getResourcesForApplication(supplied).getString(supplied.labelRes);
            if (!"Widget fixture".equals(label)) {
                fail("foreign public APK label " + label);
                return;
            }
            report("public APK supplied ApplicationInfo label " + label + " before provider discovery");
        } catch (Exception failure) {
            fail("public APK supplied ApplicationInfo resources: " + failure);
            return;
        }
        providers();
    }

    /** Waits on the main thread, without blocking it, until {@code done} holds. */
    private void await(String what, BooleanSupplier done, Runnable next) {
        long deadline = SystemClock.uptimeMillis() + STEP_TIMEOUT_MS;
        Runnable poll = new Runnable() {
            @Override public void run() {
                boolean ok;
                try {
                    ok = done.getAsBoolean();
                } catch (RuntimeException failure) {
                    fail(what + ": " + failure);
                    return;
                }
                if (ok) {
                    next.run();
                } else if (SystemClock.uptimeMillis() > deadline) {
                    fail(what + " (timed out; widget shows " + texts(mView) + ")");
                } else {
                    mHandler.postDelayed(this, 100);
                }
            }
        };
        mHandler.post(poll);
    }

    private void providers() {
        List<AppWidgetProviderInfo> list = mManager.getInstalledProvidersForPackage(PROVIDER_PACKAGE, null);
        List<String> names = new ArrayList<>();
        for (AppWidgetProviderInfo info : list) {
            names.add(info.provider.getShortClassName());
            if (info.provider.getClassName().endsWith(".CounterProvider")) mCounter = info;
            if (info.provider.getClassName().endsWith(".ConfiguredProvider")) mConfigured = info;
        }
        java.util.Collections.sort(names);
        report("providers " + names);
        if (mCounter == null || mConfigured == null || list.size() != 3) {
            fail("providers");
            return;
        }
        // AppWidgetManager converted the service's raw dimensions with this process's display.
        if (mCounter.minWidth != dp(180) || mCounter.minHeight != dp(110)
                || mCounter.maxResizeWidth != dp(400) || mCounter.targetCellWidth != 3
                || mCounter.updatePeriodMillis != 60000
                || !new ComponentName(PROVIDER_PACKAGE, PROVIDER_PACKAGE + ".ConfigureActivity")
                        .equals(mCounter.configure)
                || mCounter.resizeMode != AppWidgetProviderInfo.RESIZE_BOTH) {
            fail("CounterProvider info " + mCounter);
            return;
        }
        report("counter info " + mCounter.loadLabel(getPackageManager()) + " min "
                + mCounter.minWidth + "x" + mCounter.minHeight + " resize " + mCounter.resizeMode
                + " features " + mCounter.widgetFeatures);
        report("pin supported " + mManager.isRequestPinAppWidgetSupported());
        bind();
    }

    private void bind() {
        mHost = new AppWidgetHost(this, HOST_ID);
        mHost.startListening();
        mId = mHost.allocateAppWidgetId();
        if (!mManager.bindAppWidgetIdIfAllowed(mId, mCounter.provider)) {
            fail("bind " + mId);
            return;
        }
        report("bound " + mId);
        mView = mHost.createView(this, mId, mCounter);
        mContent.addView(mView, new FrameLayout.LayoutParams(dp(250), dp(150)));
        await("first update", () -> text("count 0") != null, this::size);
    }

    private void size() {
        report("applied " + texts(mView));
        Rect padding = AppWidgetHostView.getDefaultPaddingForWidget(this, mCounter.provider, null);
        float density = getResources().getDisplayMetrics().density;
        mExpectedWidth = (int) (250 - (padding.left + padding.right) / density);
        mExpectedHeight = (int) (150 - (padding.top + padding.bottom) / density);
        mView.updateAppWidgetSize(new Bundle(), List.of(new SizeF(250, 150)));
        String expected = "size " + mExpectedWidth + "x" + mExpectedHeight;
        await("size " + expected, () -> text("count 0 " + expected) != null, this::click);
    }

    private void click() {
        Bundle options = mManager.getAppWidgetOptions(mId);
        ArrayList<SizeF> sizes = options.getParcelableArrayList(AppWidgetManager.OPTION_APPWIDGET_SIZES, SizeF.class);
        report("size reported " + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_WIDTH) + "x"
                + options.getInt(AppWidgetManager.OPTION_APPWIDGET_MIN_HEIGHT) + " sizes " + sizes);
        TextView text = text("count 0");
        if (text == null || !text.performClick()) {
            fail("click");
            return;
        }
        await("click update", () -> text("count 1") != null, this::items);
    }

    private void items() {
        report("clicked " + texts(mView));
        await("collection items", () -> items(mView).contains("alpha0"), () -> {
            report("items " + items(mView));
            if (!clickItem(0)) {
                fail("item 0 click");
                return;
            }
            await("partial update", () -> text("item 0") != null, this::dataChange);
        });
    }

    private void dataChange() {
        report("partially updated " + texts(mView));
        if (!clickItem(2)) {
            fail("item 2 click");
            return;
        }
        await("data change", () -> items(mView).contains("alpha1"), () -> {
            report("data changed " + items(mView) + " text " + texts(mView));
            if (text("item 0") == null) {
                fail("the partial update did not stay");
                return;
            }
            configure();
        });
    }

    private void configure() {
        mConfiguredId = mHost.allocateAppWidgetId();
        if (!mManager.bindAppWidgetIdIfAllowed(mConfiguredId, mConfigured.provider)) {
            fail("bind configured");
            return;
        }
        report("bound configured " + mConfiguredId);
        mHost.startAppWidgetConfigureActivityForResult(this, mConfiguredId, 0, REQUEST_CONFIGURE, null);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQUEST_CONFIGURE) return;
        int id = data == null ? -1 : data.getIntExtra(AppWidgetManager.EXTRA_APPWIDGET_ID, -1);
        report("configured " + id + " result " + (resultCode == RESULT_OK ? "OK" : resultCode));
        if (resultCode != RESULT_OK || id != mConfiguredId) {
            fail("configuration result");
            return;
        }
        mHandler.post(this::remove);
    }

    private void remove() {
        mHost.deleteAppWidgetId(mId);
        mHost.deleteAppWidgetId(mConfiguredId);
        int[] left = mHost.getAppWidgetIds();
        report("removed, host has " + left.length + " widgets");
        if (left.length != 0) {
            fail("widgets left");
            return;
        }
        cleanUp();
        report("all steps ran");
        finish();
    }

    private void cleanUp() {
        if (mHost == null) return;
        try {
            mHost.stopListening();
            mHost.deleteHost();
        } catch (RuntimeException ignored) {
            // Reported by the failing step already.
        }
    }

    // --- the applied views --------------------------------------------------------------------

    private TextView text(String prefix) {
        return find(mView, prefix);
    }

    private static TextView find(View view, String prefix) {
        if (view instanceof TextView text && text.getText() != null
                && text.getText().toString().startsWith(prefix)) {
            return text;
        }
        if (view instanceof ViewGroup group && !(view instanceof AbsListView)) {
            for (int i = 0; i < group.getChildCount(); i++) {
                TextView found = find(group.getChildAt(i), prefix);
                if (found != null) return found;
            }
        }
        return null;
    }

    private static List<String> texts(View view) {
        List<String> out = new ArrayList<>();
        collect(view, out);
        return out;
    }

    private static void collect(View view, List<String> out) {
        if (view instanceof TextView text) out.add(String.valueOf(text.getText()));
        if (view instanceof ViewGroup group && !(view instanceof AbsListView)) {
            for (int i = 0; i < group.getChildCount(); i++) collect(group.getChildAt(i), out);
        }
    }

    private static AbsListView list(View view) {
        if (view instanceof AbsListView list) return list;
        if (view instanceof ViewGroup group) {
            for (int i = 0; i < group.getChildCount(); i++) {
                AbsListView found = list(group.getChildAt(i));
                if (found != null) return found;
            }
        }
        return null;
    }

    /** The collection's items, as the adapter the RemoteViews set makes them. */
    private static List<String> items(View root) {
        List<String> out = new ArrayList<>();
        AbsListView list = list(root);
        Adapter adapter = list == null ? null : list.getAdapter();
        if (adapter == null) return out;
        for (int i = 0; i < adapter.getCount(); i++) out.addAll(texts(adapter.getView(i, null, list)));
        return out;
    }

    private boolean clickItem(int position) {
        AbsListView list = list(mView);
        Adapter adapter = list == null ? null : list.getAdapter();
        if (adapter == null || adapter.getCount() <= position) return false;
        View item = null;
        int first = list.getFirstVisiblePosition();
        if (position >= first && position - first < list.getChildCount()) {
            item = list.getChildAt(position - first);
        }
        if (item == null) item = adapter.getView(position, null, list);
        return list.performItemClick(item, position, adapter.getItemId(position));
    }
}
