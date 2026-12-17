/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
package com.gesher.webviewlifecycle;

import android.app.Activity;
import android.webkit.CookieManager;
import android.webkit.WebView;
import java.lang.reflect.Field;
import java.lang.reflect.Method;

final class Checks {
    interface Operation { void run() throws Exception; }
    static void require(boolean value) { if (!value) throw new AssertionError("Lifecycle contract failed"); }
    static Object provider() throws Exception {
        Field field=Class.forName("android.webkit.WebViewFactory").getDeclaredField("sProviderInstance");
        field.setAccessible(true);
        return field.get(null);
    }
    static String suffix() throws Exception {
        Method method=Class.forName("android.webkit.WebViewFactory").getDeclaredMethod("getDataDirectorySuffix");
        method.setAccessible(true);
        return (String)method.invoke(null);
    }
    static void installAgain() throws Exception {
        Class.forName("com.gesher.app.webview.GesherWebView").getMethod("install").invoke(null);
    }
    static void configure(Activity activity) throws Exception {
        Object version=Class.forName("com.gesher.app.webview.WebView2Host").getMethod("runtimeVersion").invoke(null);
        require(version instanceof String && !((String)version).isEmpty());
        Method method=Class.forName("com.gesher.app.webview.GesherWebView").getDeclaredMethod("configure",android.content.Context.class);
        method.setAccessible(true);
        method.invoke(null,activity);
    }
    static boolean configured() throws Exception {
        Field field=Class.forName("com.gesher.app.webview.GesherWebView").getDeclaredField("sConfigured");
        field.setAccessible(true);
        return field.getBoolean(null);
    }
    static java.io.File dataDirectory() throws Exception {
        Field field=Class.forName("com.gesher.app.webview.GesherWebView").getDeclaredField("sDataDirectory");
        field.setAccessible(true);
        return (java.io.File)field.get(null);
    }
    static String userDataFolder() throws Exception {
        Field field=Class.forName("com.gesher.app.webview.GesherWebView").getDeclaredField("sUserDataFolder");
        field.setAccessible(true);
        return (String)field.get(null);
    }
    /** Each UTF-16 unit as four hex digits: logs need not keep private-use characters. */
    static String hex(String value) {
        StringBuilder sb=new StringBuilder();
        for(char c:value.toCharArray()) sb.append(String.format(java.util.Locale.ROOT,"%04x",(int)c));
        return sb.toString();
    }
    /** Creates the process's WebView2 environment and profile: a cookie written and read back. */
    static void cookieRoundTrip(String url) throws Exception {
        CookieManager cookies=CookieManager.getInstance();
        // One bounded wait (30 s) for a cold WebView2 start: the write's callback arrives on a
        // thread of our own, as this activity's main thread is blocked here.
        long start=System.nanoTime();
        long deadline=start+java.util.concurrent.TimeUnit.SECONDS.toNanos(30);
        android.os.HandlerThread thread=new android.os.HandlerThread("viewlife-cookie");
        thread.start();
        try {
            java.util.concurrent.CountDownLatch done=new java.util.concurrent.CountDownLatch(1);
            boolean[] stored=new boolean[1];
            new android.os.Handler(thread.getLooper()).post(()->cookies.setCookie(url,"profile=written",ok->{
                stored[0]=Boolean.TRUE.equals(ok);
                done.countDown();
            }));
            boolean called=done.await(deadline-System.nanoTime(),java.util.concurrent.TimeUnit.NANOSECONDS);
            System.out.println("viewlife: cookie write callback="+called+" stored="+stored[0]
                    +" ms="+(System.nanoTime()-start)/1000000);
            require(called && stored[0]);
        } finally {
            thread.quitSafely();
        }
        // The profile may show the new cookie to a read only a moment later.
        String value=null;
        int reads=0;
        do {
            if (reads++>0) Thread.sleep(200);
            value=cookies.getCookie(url);
        } while((value==null || !value.contains("profile=written")) && System.nanoTime()<deadline);
        System.out.println("viewlife: cookie reads="+reads+" ms="+(System.nanoTime()-start)/1000000);
        require(value!=null && value.contains("profile=written"));
    }
    static void disabled(Operation action) throws Exception {
        try { action.run(); throw new AssertionError("Disabled WebView API succeeded"); }
        catch (IllegalStateException expected) {
            require(expected.getMessage()!=null && expected.getMessage().contains("disabled"));
        }
    }
    static void disableAfterUse() {
        try { WebView.disableWebView(); throw new AssertionError("Used WebView was disabled"); }
        catch (IllegalStateException expected) { require(expected.getMessage().contains("initialized")); }
    }
    static void initialized() throws Exception {
        require(LifecycleApplication.providerInitiallyNull);
        require(LifecycleApplication.setupFailure==null);
        CookieManager first=CookieManager.getInstance();
        require(first!=null && provider()!=null && first==CookieManager.getInstance());
    }
    static void report(Activity activity,String name,Operation action) {
        try { action.run(); System.out.println("viewlife: PASS "+name); }
        catch (Throwable error) {
            System.out.println("viewlife: FAIL "+name+" kind="+error.getClass().getSimpleName());
            error.printStackTrace(System.out);
        }
        finally { activity.finish(); }
    }
}
