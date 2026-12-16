package com.gesher.app.webview;

import static com.gesher.app.locale.UiText.text;

import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Picture;
import android.graphics.Rect;
import android.graphics.drawable.Drawable;
import android.net.Uri;
import android.net.http.SslCertificate;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import android.print.PrintDocumentAdapter;
import android.util.Base64;
import android.util.Log;
import android.view.DragEvent;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityNodeProvider;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.net.http.SslError;
import android.webkit.ClientCertRequest;
import android.webkit.ConsoleMessage;
import android.webkit.DownloadListener;
import android.webkit.GeolocationPermissions;
import android.webkit.HttpAuthHandler;
import android.webkit.JsDialogHelper;
import android.webkit.PermissionRequest;
import android.webkit.SslErrorHandler;
import android.webkit.WebStorage;
import android.webkit.JsPromptResult;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.ValueCallback;
import android.webkit.WebBackForwardList;
import android.webkit.WebChromeClient;
import android.webkit.WebMessage;
import android.webkit.WebMessagePort;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.webkit.WebViewProvider;
import android.webkit.WebViewRenderProcess;
import android.webkit.WebViewRenderProcessClient;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedWriter;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.URLDecoder;
import java.nio.charset.StandardCharsets;
import java.security.Principal;
import java.security.PrivateKey;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.FutureTask;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * One android.webkit.WebView on WebView2 (docs/webview.md, ADR 0041): its
 * WebViewProvider, ViewDelegate and ScrollDelegate. The WebView2 controller
 * (WebView2Host) lives in a child window of the app's Win32 window, kept at the view's
 * visible bounds (a ViewTreeObserver's pre-draw, scroll and layout callbacks); what
 * WebView2 reports reaches the app's WebViewClient and WebChromeClient on the WebView's
 * Looper.
 */
final class GesherWebViewProvider implements WebViewProvider, WebViewProvider.ViewDelegate,
        WebViewProvider.ScrollDelegate, WebView2Host.Client {
    private static final String TAG = GesherWebView.TAG;
    /** WebView.setWebContentsDebuggingEnabled. */
    static volatile boolean sDevTools;
    /**
     * host:port pairs whose client certificate request an app cancelled: like Android's
     * WebView, later requests from them go on without a certificate without asking the
     * app again, until WebView.clearClientCertPreferences. WebView2 keeps its own
     * no-certificate answer per host for the browser process's lifetime and cannot be
     * told to forget it, so after a clear such a host may still not ask again.
     */
    private static final Set<String> sDeniedClientCerts = ConcurrentHashMap.newKeySet();

    /** WebView.clearClientCertPreferences. */
    static void clearClientCertPreferences() {
        sDeniedClientCerts.clear();
    }

    /** The process's first page load is logged (tests/e2e: expectLog). */
    private static boolean sFirstPage;
    /** Main-frame loads finished in this process, numbered in their log lines. */
    private static final AtomicInteger sPagesFinished = new AtomicInteger();
    private static final ExecutorService sRequests = Executors.newCachedThreadPool(r -> {
        Thread t = new Thread(r, "WebView requests");
        t.setDaemon(true);
        return t;
    });
    private static final long WAIT_FOR_UI_MS = 5000;

    private final WebView mView;
    private final WebView.PrivateAccess mAccess;
    private final Context mContext;
    private final Handler mUi;
    private final GesherWebSettings mSettings;
    private final WebViewDarkening mDarkening;
    private volatile WebView2Host mHost;
    private boolean mDestroyed;
    /** FileOriginCors's Fetch interception is on (UI thread). */
    private boolean mFileOriginCors;
    /** getAllowUniversalAccessFromFileURLs, for the WebView thread (applyFileOriginCors). */
    private volatile boolean mUniversalAccess;
    /**
     * FileOriginCors's changed answers in flight (callback id to the plain continue that
     * replaces a refused one), settled on the WebView thread in onEvent.
     */
    private final Map<Long, String> mFetchFallbacks = new ConcurrentHashMap<>();
    /**
     * The main frame shows a file page (WebView2's SourceChanged, on the WebView thread): only
     * then do its requests get FileOriginCors's relief, as on Android, where a page of another
     * origin cannot frame a file: page.
     */
    private volatile boolean mFileDocument;

    private volatile WebViewClient mClient = new WebViewClient();
    private volatile WebChromeClient mChrome;
    private volatile DownloadListener mDownloadListener;
    private volatile boolean mOverridesNavigation;
    private volatile boolean mInterceptsRequests;
    private final Map<String, Object> mInterfaces = new ConcurrentHashMap<>();
    private final boolean mRequireAnnotation;
    private final JsBridgeDispatcher mBridgeDispatcher;
    private final String mBridgeEndpoint = "/.gesher-js-bridge/" + java.util.UUID.randomUUID();

    // What WebView2 reported (the WebView's Looper).
    private String mUrl;
    private String mOriginalUrl;
    private String mTitle;
    private int mProgress = 100;
    private boolean mCanGoBack;
    private boolean mCanGoForward;
    private int mContentHeight;
    private boolean mPaused;

    private final AtomicLong mNextCallback = new AtomicLong(1);
    private final Map<Long, ValueCallback<String>> mScriptCallbacks = new ConcurrentHashMap<>();
    /** DevTools protocol results (the result's JSON, or null on an error). */
    private final Map<Long, ValueCallback<String>> mDevToolsCallbacks = new ConcurrentHashMap<>();
    /** Results a thread waits for (capturePicture, findAll): answered on the WebView thread. */
    private final Map<Long, Sync> mSync = new ConcurrentHashMap<>();
    /** The ends of WebMessagePorts sent to the page, by id. */
    private final Map<String, GesherWebMessagePort> mPagePorts = new ConcurrentHashMap<>();
    private volatile GesherBackForwardList mHistory = GesherBackForwardList.EMPTY;
    private WebView.FindListener mFindListener;
    /** WebView2's Find API is there (else PageScripts.find). */
    private boolean mNativeFind = true;
    private String mFindTerm;
    /** Windows file dialogs open for the page's file choosers (their Windows paths), by id. */
    private final Map<Long, ValueCallback<String[]>> mFileDialogs = new ConcurrentHashMap<>();
    private static final Map<String, String[]> sHttpAuth = new ConcurrentHashMap<>();

    private static final class Sync {
        final CountDownLatch done = new CountDownLatch(1);
        volatile int hresult;
        volatile String text;
        volatile byte[] bytes;
    }

    /** androidx.webkit's WebMessageListeners (ADR 0058), by JavaScript object name. */
    private final Map<String, MessageListener> mMessageListeners =
            Collections.synchronizedMap(new LinkedHashMap<>());
    /** androidx.webkit's document-start scripts, in the order they were added. */
    private final List<StartScript> mStartScripts =
            new java.util.concurrent.CopyOnWriteArrayList<>();
    /** navigator.geolocation from Gesher's LocationManager (ADR 0058). */
    private final GeolocationShim mGeolocation = new GeolocationShim(this);

    static final class MessageListener {
        final String name;
        final String[] rules;
        final java.lang.reflect.InvocationHandler listener;
        final Map<String, Object> replyProxies = new ConcurrentHashMap<>();

        MessageListener(String name, String[] rules, java.lang.reflect.InvocationHandler listener) {
            this.name = name;
            this.rules = rules;
            this.listener = listener;
        }
    }

    static final class StartScript {
        final String script;
        final String[] rules;

        StartScript(String script, String[] rules) {
            this.script = script;
            this.rules = rules;
        }
    }

    // ---- For androidx.webkit's glue (SupportLib) and GeolocationShim ----

    WebView view() {
        return mView;
    }

    Context context() {
        return mContext;
    }

    WebView2Host host() {
        return mHost;
    }

    WebChromeClient chrome() {
        return mChrome;
    }

    GesherWebSettings settings() {
        return mSettings;
    }

    String currentUrl() {
        return mUrl;
    }

    Handler uiHandler() {
        return mUi;
    }

    /** The origin ("scheme://host[:port]/") the app sees for a WebView2 URL. */
    static String originOf(String webView2Url) {
        return appOrigin(webView2Url);
    }

    void addMessageListener(String name, String[] rules,
            java.lang.reflect.InvocationHandler listener) {
        if (name == null || name.isEmpty() || listener == null) {
            throw new IllegalArgumentException("a JavaScript object name and a listener are needed");
        }
        if (!name.matches("[A-Za-z_$][A-Za-z0-9_$]*")) {
            throw new IllegalArgumentException("not a JavaScript identifier: " + name);
        }
        String[] r = checkRules(rules);
        synchronized (mMessageListeners) {
            if (mMessageListeners.containsKey(name)) {
                throw new IllegalArgumentException(name + " is already added");
            }
            mMessageListeners.put(name, new MessageListener(name, r, listener));
        }
        runOnUi(this::updateDocumentScript);
    }

    void removeMessageListener(String name) {
        if (mMessageListeners.remove(name) != null) runOnUi(this::updateDocumentScript);
    }

    StartScript addStartScript(String script, String[] rules) {
        if (script == null) throw new IllegalArgumentException("null script");
        StartScript s = new StartScript(script, checkRules(rules));
        mStartScripts.add(s);
        runOnUi(this::updateDocumentScript);
        return s;
    }

    void removeStartScript(StartScript s) {
        if (mStartScripts.remove(s)) runOnUi(this::updateDocumentScript);
    }

    /** A JavaScriptReplyProxy's message to the page's object {@code name}. */
    void postToListener(String name, String data) {
        postToListener(name, new WebMessage(data));
    }

    void postToListener(String name, WebMessage message) {
        WebView2Host host = mHost;
        if (host == null) return;
        try {
            JSONObject m = new JSONObject();
            m.put("gesher", "listener");
            m.put("name", name);
            WebMessagePayload.write(m, message);
            host.postWebMessage(m.toString());
        } catch (org.json.JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private void runOnUi(Runnable r) {
        if (Looper.myLooper() == mUi.getLooper()) r.run(); else mUi.post(r);
    }

    /** Android's allowed origin rules, checked as AwContents checks them. */
    private static String[] checkRules(String[] rules) {
        if (rules == null) throw new IllegalArgumentException("null allowedOriginRules");
        for (String r : rules) {
            if (r == null || !(r.equals("*") || r.matches(
                    "[a-zA-Z][a-zA-Z0-9+.-]*://(\\*\\.)?[^:/*]*(:\\d+)?/?"))) {
                throw new IllegalArgumentException("not an origin rule: " + r);
            }
        }
        return rules.clone();
    }

    /**
     * loadDataWithBaseURL: the document the main-frame request for its base URL is
     * answered with, once for each of the WebView's own navigations of that URL (a
     * superseded navigation's request can come first, then the next one's; a reload), until
     * another load or a page's own navigation replaces it. Other requests for the URL (a
     * frame of the same URL, as Android loads the URL itself there) are not answered with it.
     */
    private static final class PendingData {
        /** The base URL's document as WebView2 reports it (ApiNavigations.document). */
        final String url;
        final String mime;
        final byte[] body;
        /** The load's ApiNavigations number; published with its immutable data. */
        final long number;
        /** An own navigation of the URL started and its main document was not answered yet. */
        final AtomicBoolean answer = new AtomicBoolean();

        PendingData(String url, String mime, byte[] body) {
            this(url, mime, body, 0);
        }

        PendingData(String url, String mime, byte[] body, long number) {
            this.url = ApiNavigations.document(url);
            this.mime = mime;
            this.body = body;
            this.number = number;
        }
    }
    private final AtomicReference<PendingData> mPendingData = new AtomicReference<>();
    /** Opt-in event-order diagnostics; never include document bodies or addresses. */
    private static final boolean TRACE_NAVIGATION =
            "1".equals(System.getenv("GESHER_TRACE_WEBVIEW_NAVIGATION"));

    private void traceNavigation(String message) {
        GesherWebView.log("navigation-trace java provider=" + System.identityHashCode(this)
                + " " + message);
    }
    /** The WebView's own loads not started yet (onNavigationStarting). */
    private final ApiNavigations mApiNavigations = new ApiNavigations();
    private final NetworkNavigationErrors mNetworkErrors = new NetworkNavigationErrors();
    private final WebViewAuthBridge.Endpoint mAuthBridge;
    /** The WebView thread's last NavigationStarting was one of the WebView's own loads. */
    private boolean mStartingApi;
    /** A pending intent fallback cannot replace a newer navigation or stop request. */
    private final AtomicLong mNavigationGeneration = new AtomicLong();

    // Bounds (the WebView's Looper).
    private boolean mAttached;
    private final long[] mPlaced = new long[10];
    private boolean mPlacedOnce;
    private static final int[] NO_SHAPES = new int[0];
    private static final int MAX_RETAINED_NESTED_SHAPE_INTS = 4096;
    private int[] mPlacedHoles = NO_SHAPES;
    // Outline providers are application callbacks: even one Looper may have nested
    // collections. Cache the ordinary pass and one nested pass; deeper reentry owns
    // temporary scratch. Do not retain a large exceptional nested polygon buffer.
    private final BoundsScratch[] mBoundsScratch = new BoundsScratch[2];
    private int mBoundsDepth;
    private long mBoundsCompletion;
    private volatile CountDownLatch mParked;

    private final ViewTreeObserver.OnPreDrawListener mPreDraw = () -> {
        updateBounds();
        return true;
    };
    private final ViewTreeObserver.OnScrollChangedListener mScrolled = this::updateBounds;
    private final ViewTreeObserver.OnGlobalLayoutListener mLaidOut = this::updateBounds;

    GesherWebViewProvider(WebView view, WebView.PrivateAccess access) {
        mView = view;
        mAccess = access;
        mContext = view.getContext();
        Looper looper = Looper.myLooper() != null ? Looper.myLooper() : Looper.getMainLooper();
        mUi = new Handler(looper);
        mAuthBridge = new WebViewAuthBridge.Endpoint(new WebViewAuthBridge.Transport() {
            @Override public void command(String session, String method, String parameters, long token) {
                WebView2Host host = mHost;
                if (host != null) host.authCommand(session, method, parameters, token);
            }
            @Override public void session(String session, String target) {
                WebView2Host host = mHost;
                if (host != null) host.authSession(session, target);
            }
            @Override public void ready(boolean available) {
                WebView2Host host = mHost;
                if (host != null) host.authReady(available);
                if (!available) GesherWebView.log("HTTP authentication bridge unavailable");
            }
            @Override public void unavailable(String reason) {
                WebView2Host host = mHost;
                if (host != null) host.authReady(false);
                GesherWebView.log("HTTP authentication bridge unavailable: " + reason);
            }
            @Override public void diagnostic(String message) { GesherWebView.log(message); }
        }, new WebViewAuthBridge.Scheduler() {
            @Override public void post(Runnable work) { mUi.post(work); }
            @Override public void later(Runnable work, long milliseconds) { mUi.postDelayed(work, milliseconds); }
        }, new WebViewAuthBridge.Scheduler() {
            private final Handler coordinator = new Handler(Looper.getMainLooper());
            @Override public void post(Runnable work) { coordinator.post(work); }
            @Override public void later(Runnable work, long milliseconds) { coordinator.postDelayed(work, milliseconds); }
        }, this::promptHttpAuth);
        mRequireAnnotation = mContext.getApplicationInfo().targetSdkVersion >= 17;
        mBridgeDispatcher = new JsBridgeDispatcher(mInterfaces, mRequireAnnotation);
        GesherWebView.configure(mContext);
        mSettings = new GesherWebSettings(GesherWebView.defaultUserAgent(), this::settingsChanged);
        mDarkening = new WebViewDarkening((method, parameters, completed) ->
                devTools(method, parameters, result -> {
                    boolean success = result != null;
                    if (success) {
                        try { success = !new JSONObject(result).has("error"); }
                        catch (Exception failure) { success = false; }
                    }
                    completed.accept(success);
                }), GesherWebView::log);
    }

    // ---- WebViewProvider ----

    @Override
    public void init(Map<String, Object> javaScriptInterfaces, boolean privateBrowsing) {
        if (javaScriptInterfaces != null) {
            for (Map.Entry<String, Object> e : javaScriptInterfaces.entrySet()) {
                if (e.getKey() != null && e.getValue() != null) {
                    mInterfaces.put(e.getKey(), e.getValue());
                }
            }
        }
        float density = mContext.getResources().getDisplayMetrics().density;
        mHost = WebView2Host.create(this, density > 0 ? density : 1, 0xffffffff);
        if (mHost == null) {
            GesherWebView.log("no WebView2 for this WebView: " + WebView2Host.runtimeError());
            return;
        }
        mHost.setBridgeEndpoint(mBridgeEndpoint);
        applySettings();
        updateDocumentScript();
        // <input type=file>: WebChromeClient.onShowFileChooser, else a Windows file dialog.
        mHost.listenDevTools("Page.fileChooserOpened");
        mHost.callDevTools("Page.enable", "{}", 0);
        mHost.callDevTools("Page.setInterceptFileChooserDialog", "{\"enabled\":true}", 0);
    }

    private void settingsChanged() {
        if (Looper.myLooper() == mUi.getLooper()) {
            applySettings();
        } else {
            mUi.post(this::applySettings);
        }
    }

    private void applySettings() {
        if (mHost == null) return;
        WebSettings s = mSettings;
        boolean zoom = s.supportZoom() && s.getBuiltInZoomControls();
        boolean intercept = mInterceptsRequests || s.getBlockNetworkLoads()
                || s.getBlockNetworkImage() || !s.getLoadsImagesAutomatically();
        mHost.setSettings(s.getJavaScriptEnabled(), zoom, zoom, sDevTools, intercept,
                s.getSafeBrowsingEnabled(), s.getUserAgentString());
        applyDarkening();
        applyFileOriginCors();
        // Text zoom scales the text alone (PageScripts.textZoom), not the page.
        int textZoom = s.getTextZoom() > 0 ? s.getTextZoom() : 100;
        if (textZoom != mTextZoom) {
            mTextZoom = textZoom;
            evaluateJavaScript(PageScripts.textZoom(textZoom), null);
        }
        updateDocumentScript();
    }

    private int mTextZoom = 100;

    private String mLastDocumentScript;

    private void updateDocumentScript() {
        if (mHost == null) return;
        StringBuilder script = new StringBuilder();
        if (!mSettings.getDomStorageEnabled()) {
            // DOM storage off (Android's default): no localStorage or sessionStorage.
            script.append("try { Object.defineProperty(window, 'localStorage', {value: null});"
                    + " Object.defineProperty(window, 'sessionStorage', {value: null}); }"
                    + " catch (e) {}\n");
        }
        script.append(PageScripts.PORTS);
        if (mTextZoom != 100) script.append(PageScripts.textZoom(mTextZoom));
        script.append(JsBridge.script(mInterfaces, mRequireAnnotation, mBridgeEndpoint));
        // androidx.webkit (ADR 0058): WebMessageListeners' objects, then the app's
        // document-start scripts, in the order they were added.
        script.append(PageScripts.ORIGINS);
        script.append(GeolocationShim.SCRIPT);
        for (MessageListener l : mMessageListeners.values()) {
            script.append(PageScripts.messageListener(l.name, l.rules));
        }
        for (StartScript s : mStartScripts) {
            script.append(PageScripts.documentStartScript(s.script, s.rules));
        }
        String s = script.toString();
        if (s.equals(mLastDocumentScript)) return;
        mLastDocumentScript = s;
        mHost.setDocumentScript(s);
    }

    @Override
    public void setHorizontalScrollbarOverlay(boolean overlay) {
    }

    @Override
    public void setVerticalScrollbarOverlay(boolean overlay) {
    }

    @Override
    public boolean overlayHorizontalScrollbar() {
        return true;
    }

    @Override
    public boolean overlayVerticalScrollbar() {
        return false;
    }

    @Override
    public int getVisibleTitleHeight() {
        return 0;
    }

    @Override
    public SslCertificate getCertificate() {
        return null;
    }

    @Override
    public void setCertificate(SslCertificate certificate) {
    }

    @Override
    public void savePassword(String host, String username, String password) {
    }

    @Override
    public void setHttpAuthUsernamePassword(String host, String realm, String username,
            String password) {
        if (host != null && realm != null) {
            sHttpAuth.put(host + "\n" + realm, new String[] {username, password});
        }
    }

    @Override
    public String[] getHttpAuthUsernamePassword(String host, String realm) {
        return host != null && realm != null ? sHttpAuth.get(host + "\n" + realm) : null;
    }

    @Override
    public void destroy() {
        mAuthBridge.close();
        mNetworkErrors.clear();
        mNavigationGeneration.incrementAndGet();
        WebView2Host host;
        synchronized (mPagePorts) {
            if (mDestroyed) return;
            mDestroyed = true;
            host = mHost;
            mHost = null;
        }
        retirePagePorts();
        mBridgeDispatcher.close();
        removeListeners();
        mGeolocation.pageGone();
        stopFileOriginCors(host);
        if (host != null) host.destroy();
    }

    @Override
    public void setNetworkAvailable(boolean networkUp) {
    }

    @Override
    public WebBackForwardList saveState(Bundle outState) {
        if (outState != null && mUrl != null) outState.putString("gesher.webview.url", mUrl);
        return null;
    }

    @Override
    public boolean savePicture(Bundle b, File dest) {
        return false;
    }

    @Override
    public boolean restorePicture(Bundle b, File src) {
        return false;
    }

    @Override
    public WebBackForwardList restoreState(Bundle inState) {
        String url = inState != null ? inState.getString("gesher.webview.url") : null;
        if (url != null) loadUrl(url);
        return null;
    }

    @Override
    public void loadUrl(String url, Map<String, String> additionalHttpHeaders) {
        if (url == null) return;
        if (url.startsWith("javascript:")) {
            evaluateJavaScript(Uri.decode(url.substring("javascript:".length())), null);
            return;
        }
        StringBuilder headers = new StringBuilder();
        if (additionalHttpHeaders != null) {
            for (Map.Entry<String, String> h : additionalHttpHeaders.entrySet()) {
                headers.append(h.getKey()).append(": ").append(h.getValue()).append("\r\n");
            }
        }
        mOriginalUrl = url;
        navigate(FileUrls.toWebView2(url), headers.toString());
    }

    @Override
    public void loadUrl(String url) {
        loadUrl(url, null);
    }

    private void navigate(String webView2Url, String headers) {
        navigate(webView2Url, headers, null);
    }

    /** A load of the WebView's own; {@code data} answers its main document (or none). */
    private void navigate(String webView2Url, String headers, PendingData data) {
        mNavigationGeneration.incrementAndGet();
        if (mHost == null) {
            GesherWebView.log("loading " + webView2Url + ": WebView2 is unavailable");
            return;
        }
        long number = mApiNavigations.issued(webView2Url);
        mPendingData.set(data == null ? null : new PendingData(data.url, data.mime, data.body, number));
        if (TRACE_NAVIGATION) traceNavigation("event=issued api=" + number
                + " inline=" + (data != null));
        mHost.navigate(webView2Url, headers, number);
    }

    @Override
    public void postUrl(String url, byte[] postData) {
        if (url == null) return;
        if (!url.startsWith("http:") && !url.startsWith("https:")) {
            // As Android: other URLs load without the data.
            loadUrl(url);
            return;
        }
        mOriginalUrl = url;
        if (mHost == null) {
            GesherWebView.log("posting to " + url + ": WebView2 is unavailable");
            return;
        }
        // NavigateWithWebResourceRequest with the body, form-encoded as Android posts it.
        mNavigationGeneration.incrementAndGet();
        mPendingData.set(null);
        mHost.navigate(url, "Content-Type: application/x-www-form-urlencoded\r\n", "POST",
                postData != null ? postData : new byte[0], mApiNavigations.issued(url));
    }

    @Override
    public void loadData(String data, String mimeType, String encoding) {
        if (data == null) data = "";
        if (mimeType == null || mimeType.isEmpty()) mimeType = "text/html";
        String base64;
        if ("base64".equalsIgnoreCase(encoding)) {
            base64 = data;
        } else {
            // The data of a data: URL: percent escapes are decoded.
            String decoded;
            try {
                decoded = URLDecoder.decode(data.replace("+", "%2B"), "UTF-8");
            } catch (Exception e) {
                decoded = data;
            }
            base64 = Base64.encodeToString(decoded.getBytes(StandardCharsets.UTF_8),
                    Base64.NO_WRAP);
        }
        String url = "data:" + mimeType + ";charset=utf-8;base64," + base64;
        mOriginalUrl = url;
        navigate(url, "");
    }

    @Override
    public void loadDataWithBaseURL(String baseUrl, String data, String mimeType,
            String encoding, String historyUrl) {
        if (data == null) data = "";
        if (mimeType == null || mimeType.isEmpty()) mimeType = "text/html";
        byte[] bytes = "base64".equalsIgnoreCase(encoding)
                ? Base64.decode(data, Base64.DEFAULT) : data.getBytes(StandardCharsets.UTF_8);
        if (baseUrl == null || baseUrl.isEmpty() || baseUrl.startsWith("data:")
                || baseUrl.startsWith("about:")) {
            if (mHost == null) return;
            mOriginalUrl = historyUrl != null ? historyUrl : "about:blank";
            // Android's data page may load the app's assets and resources (Gmail's compose
            // editor: <script src="file:///android_asset/...">); WebView2's about:blank
            // cannot load file: URLs, so they are FileUrls' origin's.
            String html = new String(bytes, StandardCharsets.UTF_8)
                    .replace("file:///android_asset/", FileUrls.toWebView2("file:///android_asset/"))
                    .replace("file:///android_res/", FileUrls.toWebView2("file:///android_res/"));
            mNavigationGeneration.incrementAndGet();
            mPendingData.set(null);
            mHost.navigateToString(html);
            return;
        }
        // The base URL is loaded, and its main document is answered with the data.
        String url = FileUrls.toWebView2(baseUrl);
        mOriginalUrl = baseUrl;
        navigate(url, "", new PendingData(url, mimeType, bytes));
    }

    @Override
    public void evaluateJavaScript(String script, ValueCallback<String> resultCallback) {
        if (mHost == null) {
            if (resultCallback != null) mUi.post(() -> resultCallback.onReceiveValue(null));
            return;
        }
        long id = mNextCallback.getAndIncrement();
        if (resultCallback != null) mScriptCallbacks.put(id, resultCallback);
        mHost.executeScript(script, id);
    }

    @Override
    public void saveWebArchive(String filename) {
        saveWebArchive(filename, false, null);
    }

    /**
     * An MHTML web archive (the DevTools protocol's Page.captureSnapshot), as Android's
     * WebView writes it; {@code autoname}: basename is a directory and the file is named
     * after the page.
     */
    @Override
    public void saveWebArchive(String basename, boolean autoname, ValueCallback<String> callback) {
        if (mHost == null || basename == null) {
            if (callback != null) mUi.post(() -> callback.onReceiveValue(null));
            return;
        }
        devTools("Page.captureSnapshot", "{\"format\":\"mhtml\"}", json -> {
            String path = null;
            try {
                if (json != null) {
                    String data = new JSONObject(json).getString("data");
                    File file = new File(basename);
                    if (autoname) {
                        String name = Uri.parse(mUrl != null ? mUrl : "").getLastPathSegment();
                        if (name == null || name.isEmpty()) name = "index";
                        name = name.replaceAll("[^A-Za-z0-9._-]", "_");
                        if (!name.endsWith(".mht")) name = name + ".mht";
                        file = new File(basename, name);
                        for (int i = 1; file.exists(); i++) {
                            file = new File(basename, name.replace(".mht", "-" + i + ".mht"));
                        }
                    }
                    try (OutputStream out = new FileOutputStream(file)) {
                        out.write(data.getBytes(StandardCharsets.UTF_8));
                    }
                    path = file.getPath();
                }
            } catch (Exception e) {
                GesherWebView.log("saveWebArchive(" + basename + "): " + e);
                path = null;
            }
            if (callback != null) callback.onReceiveValue(path);
        });
    }

    /**
     * WebSettings.setAllowUniversalAccessFromFileURLs: FileOriginCors's interception on or off
     * (Fetch.requestPaused is answered on the WebView thread, fileOriginPaused).
     */
    private void applyFileOriginCors() {
        WebView2Host host = mHost;
        boolean want = mSettings.getAllowUniversalAccessFromFileURLs();
        mUniversalAccess = want;
        if (host == null || want == mFileOriginCors) return;
        mFileOriginCors = want;
        if (want) {
            host.listenDevTools("Fetch.requestPaused");
            devTools("Fetch.enable", FileOriginCors.ENABLE_PARAMS, result -> {
                if (result == null) {
                    GesherWebView.log("universal access from file URLs: Fetch.enable failed");
                    // The next settings change tries again.
                    mFileOriginCors = false;
                }
            });
        } else {
            devTools("Fetch.disable", "{}", null);
        }
    }

    /**
     * onEvent's part of FileOriginCors, on the WebView thread (answered here, not through the UI
     * thread, which may be busy or waiting): true when the event needs nothing more.
     */
    private boolean fileOriginEvent(int type, long id, int arg, String a, String b) {
        if (type == WebView2Host.EVENT_SOURCE_CHANGED && a != null) {
            // Before the new document's scripts run.
            mFileDocument = a.startsWith(FileUrls.ORIGIN + "/");
            return false;
        }
        if (type == WebView2Host.EVENT_DEVTOOLS_EVENT && "Fetch.requestPaused".equals(a)) {
            fileOriginPaused(b);
            return true;
        }
        return type == WebView2Host.EVENT_DEVTOOLS_RESULT && fetchAnswered(id, arg);
    }

    /**
     * destroy's part of FileOriginCors, before Destroy and in order with it: no request stays
     * paused (the host also continues pauses that come while it closes).
     */
    private void stopFileOriginCors(WebView2Host host) {
        if (host != null && mFileOriginCors) {
            mFileOriginCors = false;
            host.callDevTools("Fetch.disable", "{}", 0);
        }
        mFetchFallbacks.clear();
    }

    private static final Pattern REQUEST_ID =
            Pattern.compile("\"requestId\"\\s*:\\s*\"([^\"\\\\]+)\"");

    /**
     * Fetch.requestPaused (FileOriginCors), on the WebView thread: always answered at once, so
     * no request stays paused. While the main frame shows a file page, a cross-origin preflight
     * of the file origin is answered as allowed and its cross-origin responses get CORS headers
     * allowing it; when that answer fails, the request continues unchanged. Every other pause,
     * and every pause after the setting is turned off, continues unchanged.
     */
    private void fileOriginPaused(String json) {
        WebView2Host host = mHost;
        if (host == null || json == null) return;
        // Most pauses are not the file origin's: continue them without parsing (a request body
        // comes with the pause).
        if (!mUniversalAccess || !mFileDocument || json.indexOf(FileUrls.ORIGIN) < 0) {
            continueUnchanged(host, json);
            return;
        }
        String method = "Fetch.continueRequest";
        String params;
        String plain;
        try {
            JSONObject paused = new JSONObject(json);
            String id = paused.getString("requestId");
            params = plain = new JSONObject().put("requestId", id).toString();
            JSONObject request = paused.optJSONObject("request");
            List<String[]> headers = headerPairs(
                    request != null ? request.optJSONObject("headers") : null);
            String url = request != null ? request.optString("url", null) : null;
            if (request != null && !paused.has("responseErrorReason")
                    && FileOriginCors.applies(FileUrls.ORIGIN,
                            FileOriginCors.header(headers, "Origin"), url)) {
                if (!paused.has("responseStatusCode")) {
                    if (FileOriginCors.isPreflight(request.optString("method"), headers)) {
                        method = "Fetch.fulfillRequest";
                        params = new JSONObject().put("requestId", id).put("responseCode", 204)
                                .put("responseHeaders", headerArray(
                                        FileOriginCors.preflightHeaders(FileUrls.ORIGIN, headers)))
                                .toString();
                    }
                } else {
                    JSONObject reply = new JSONObject().put("requestId", id)
                            .put("responseCode", paused.getInt("responseStatusCode"))
                            .put("responseHeaders", headerArray(FileOriginCors.responseHeaders(
                                    FileUrls.ORIGIN,
                                    headerPairs(paused.optJSONArray("responseHeaders")))));
                    String phrase = paused.optString("responseStatusText", "");
                    if (!phrase.isEmpty()) reply.put("responsePhrase", phrase);
                    method = "Fetch.continueResponse";
                    params = reply.toString();
                }
            }
        } catch (Exception e) {
            continueUnchanged(host, json);
            return;
        }
        if (method.equals("Fetch.continueRequest")) {
            host.callDevTools(method, params, 0);
            return;
        }
        // A changed answer can be refused (the request is gone, a response the protocol does
        // not let us change): the request then continues unchanged rather than stay paused
        // (fetchAnswered).
        long callback = mNextCallback.getAndIncrement();
        mFetchFallbacks.put(callback, plain);
        host.callDevTools(method, params, callback);
    }

    /**
     * The result of one of fileOriginPaused's changed answers, on the WebView thread: when it
     * was refused, the request continues unchanged. False: not one of them.
     */
    private boolean fetchAnswered(long callback, int hresult) {
        String fallback = mFetchFallbacks.remove(callback);
        if (fallback == null) return false;
        WebView2Host host = mHost;
        if (hresult < 0 && host != null) host.callDevTools("Fetch.continueRequest", fallback, 0);
        return true;
    }

    /** Continues a pause unchanged; a pause left unanswered would hang its request. */
    private static void continueUnchanged(WebView2Host host, String json) {
        Matcher m = REQUEST_ID.matcher(json);
        if (!m.find()) {
            GesherWebView.log("universal access from file URLs: a pause with no request id");
            return;
        }
        host.callDevTools("Fetch.continueRequest",
                "{\"requestId\":" + JSONObject.quote(m.group(1)) + "}", 0);
    }

    /** The protocol's request headers ({"Name": "value", ...}) as name/value pairs. */
    private static List<String[]> headerPairs(JSONObject headers) {
        List<String[]> out = new ArrayList<>();
        if (headers == null) return out;
        for (Iterator<String> it = headers.keys(); it.hasNext(); ) {
            String name = it.next();
            out.add(new String[] {name, headers.optString(name, "")});
        }
        return out;
    }

    /** The protocol's response headers ([{"name", "value"}, ...]) as name/value pairs. */
    private static List<String[]> headerPairs(JSONArray headers) {
        List<String[]> out = new ArrayList<>();
        if (headers == null) return out;
        for (int i = 0; i < headers.length(); i++) {
            JSONObject h = headers.optJSONObject(i);
            if (h != null) out.add(new String[] {h.optString("name", ""), h.optString("value", "")});
        }
        return out;
    }

    private static JSONArray headerArray(List<String[]> headers) throws Exception {
        JSONArray out = new JSONArray();
        for (String[] h : headers) out.put(new JSONObject().put("name", h[0]).put("value", h[1]));
        return out;
    }

    private void applyDarkening() {
        if (mHost == null || mDestroyed) return;
        android.util.TypedValue value = new android.util.TypedValue();
        boolean lightTheme = mContext.getTheme() == null
                || !mContext.getTheme().resolveAttribute(com.android.internal.R.attr.isLightTheme,
                        value, true)
                || value.type != android.util.TypedValue.TYPE_INT_BOOLEAN || value.data != 0;
        mDarkening.apply(lightTheme, mContext.getApplicationInfo().targetSdkVersion,
                mSettings.isAlgorithmicDarkeningAllowed());
    }

    /** A DevTools protocol method; the callback gets its result (JSON) or null, on the UI thread. */
    private void devTools(String method, String params, ValueCallback<String> callback) {
        if (mHost == null) {
            if (callback != null) mUi.post(() -> callback.onReceiveValue(null));
            return;
        }
        long id = mNextCallback.getAndIncrement();
        if (callback != null) mDevToolsCallbacks.put(id, callback);
        mHost.callDevTools(method, params, id);
    }

    /** Waits (bounded) for a result answered on the WebView thread; null when none came. */
    private Sync await(long id, Runnable start, long millis) {
        if (mHost == null || WebView2Host.onWebViewThread()) return null;
        Sync sync = new Sync();
        mSync.put(id, sync);
        start.run();
        try {
            if (!sync.done.await(millis, TimeUnit.MILLISECONDS)) {
                mSync.remove(id);
                return null;
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            mSync.remove(id);
            return null;
        }
        return sync;
    }

    @Override
    public void stopLoading() {
        mNavigationGeneration.incrementAndGet();
        if (mHost != null) mHost.run(WebView2Host.STOP);
    }

    @Override
    public void reload() {
        mNavigationGeneration.incrementAndGet();
        if (mHost != null) mHost.run(WebView2Host.RELOAD);
    }

    @Override
    public boolean canGoBack() {
        return mCanGoBack;
    }

    @Override
    public void goBack() {
        mNavigationGeneration.incrementAndGet();
        if (mHost != null) mHost.run(WebView2Host.GO_BACK);
    }

    @Override
    public boolean canGoForward() {
        return mCanGoForward;
    }

    @Override
    public void goForward() {
        mNavigationGeneration.incrementAndGet();
        if (mHost != null) mHost.run(WebView2Host.GO_FORWARD);
    }

    @Override
    public boolean canGoBackOrForward(int steps) {
        if (steps == 0 || (steps == -1 && mCanGoBack) || (steps == 1 && mCanGoForward)) {
            return true;
        }
        return mHistory.entryId(steps) >= 0;
    }

    @Override
    public void goBackOrForward(int steps) {
        if (steps == -1) {
            goBack();
        } else if (steps == 1) {
            goForward();
        } else if (steps != 0) {
            // Page.navigateToHistoryEntry: several steps at once.
            int entry = mHistory.entryId(steps);
            if (entry >= 0) {
                mNavigationGeneration.incrementAndGet();
                devTools("Page.navigateToHistoryEntry", "{\"entryId\":" + entry + "}", null);
            }
        }
    }

    /** The history (Page.getNavigationHistory), read again after each change. */
    private void refreshHistory() {
        devTools("Page.getNavigationHistory", "{}", json -> {
            GesherBackForwardList list = json != null ? GesherBackForwardList.parse(json) : null;
            if (list != null) mHistory = list;
        });
    }

    @Override
    public boolean isPrivateBrowsingEnabled() {
        return false;
    }

    @Override
    public boolean pageUp(boolean top) {
        evaluateJavaScript(top ? "window.scrollTo(0, 0)" : "window.scrollBy(0, -window.innerHeight)",
                null);
        return true;
    }

    @Override
    public boolean pageDown(boolean bottom) {
        evaluateJavaScript(bottom ? "window.scrollTo(0, document.body.scrollHeight)"
                : "window.scrollBy(0, window.innerHeight)", null);
        return true;
    }

    @Override
    public void insertVisualStateCallback(long requestId, WebView.VisualStateCallback callback) {
        if (callback != null) mUi.post(() -> callback.onComplete(requestId));
    }

    @Override
    public void clearView() {
    }

    /**
     * What the WebView shows (CapturePreview, waited for up to 3 s) drawn into a Picture of
     * the view's size; an empty Picture when it does not come.
     */
    @Override
    public Picture capturePicture() {
        Picture picture = new Picture();
        int w = Math.max(1, mView.getWidth());
        int h = Math.max(1, mView.getHeight());
        long id = mNextCallback.getAndIncrement();
        Sync sync = await(id, () -> mHost.capturePreview(id), 3000);
        Bitmap bmp = sync != null && sync.hresult >= 0 && sync.bytes != null
                ? BitmapFactory.decodeByteArray(sync.bytes, 0, sync.bytes.length) : null;
        Canvas canvas = picture.beginRecording(w, h);
        if (bmp != null) {
            canvas.drawBitmap(bmp, null, new Rect(0, 0, w, h), null);
        }
        picture.endRecording();
        return picture;
    }

    @Override
    public PrintDocumentAdapter createPrintDocumentAdapter(String documentName) {
        return null;
    }

    @Override
    public float getScale() {
        return mContext.getResources().getDisplayMetrics().density;
    }

    @Override
    public void setInitialScale(int scaleInPercent) {
        if (mHost != null && scaleInPercent > 0) {
            float density = mContext.getResources().getDisplayMetrics().density;
            mHost.setZoom(scaleInPercent / 100.0 / (density > 0 ? density : 1));
        }
    }

    @Override
    public void invokeZoomPicker() {
    }

    @Override
    public WebView.HitTestResult getHitTestResult() {
        return new WebView.HitTestResult();
    }

    @Override
    public void requestFocusNodeHref(Message hrefMsg) {
    }

    @Override
    public void requestImageRef(Message msg) {
    }

    @Override
    public String getUrl() {
        return mUrl;
    }

    @Override
    public String getOriginalUrl() {
        return mOriginalUrl != null ? mOriginalUrl : mUrl;
    }

    @Override
    public String getTitle() {
        return mTitle;
    }

    @Override
    public Bitmap getFavicon() {
        return null;
    }

    @Override
    public String getTouchIconUrl() {
        return null;
    }

    @Override
    public int getProgress() {
        return mProgress;
    }

    @Override
    public int getContentHeight() {
        return mContentHeight;
    }

    @Override
    public int getContentWidth() {
        return mView.getWidth();
    }

    @Override
    public void pauseTimers() {
    }

    @Override
    public void resumeTimers() {
    }

    @Override
    public void onPause() {
        mPaused = true;
    }

    @Override
    public void onResume() {
        mPaused = false;
    }

    @Override
    public boolean isPaused() {
        return mPaused;
    }

    @Override
    public void freeMemory() {
    }

    @Override
    public void clearCache(boolean includeDiskFiles) {
        WebView2Host.clearBrowsingData(includeDiskFiles
                ? WebView2Host.DATA_DISK_CACHE | WebView2Host.DATA_CACHE_STORAGE
                : WebView2Host.DATA_CACHE_STORAGE, null);
    }

    @Override
    public void clearFormData() {
    }

    @Override
    public void clearHistory() {
        devTools("Page.resetNavigationHistory", "{}", json -> refreshHistory());
    }

    @Override
    public void clearSslPreferences() {
    }

    @Override
    public WebBackForwardList copyBackForwardList() {
        return mHistory;
    }

    @Override
    public void setFindListener(WebView.FindListener listener) {
        mFindListener = listener;
    }

    @Override
    public void findNext(boolean forward) {
        if (mHost == null || mFindTerm == null) return;
        if (mNativeFind) {
            mHost.find(forward ? WebView2Host.FIND_NEXT : WebView2Host.FIND_PREVIOUS, "", false,
                    false);
        } else {
            scriptFind(forward ? "next" : "previous", mFindTerm);
        }
    }

    /** Deprecated and synchronous: the script's count, waited for up to 3 s. */
    @Override
    public int findAll(String find) {
        mFindTerm = find;
        long id = mNextCallback.getAndIncrement();
        Sync sync = await(id, () -> mHost.executeScript(PageScripts.find("start", find), id), 3000);
        if (sync == null || sync.hresult < 0) return 0;
        try {
            JSONObject r = new JSONObject(sync.text);
            int count = r.optInt("count");
            WebView.FindListener listener = mFindListener;
            if (listener != null) {
                mUi.post(() -> listener.onFindResultReceived(r.optInt("active", -1) < 0 ? 0
                        : r.optInt("active"), count, true));
            }
            return count;
        } catch (Exception e) {
            return 0;
        }
    }

    /** WebView2's Find API when the runtime has it, else PageScripts.find. */
    @Override
    public void findAllAsync(String find) {
        mFindTerm = find;
        if (mHost == null) return;
        if (find == null || find.isEmpty()) {
            clearMatches();
            return;
        }
        if (mNativeFind) {
            mHost.find(WebView2Host.FIND_START, find, false, false);
        } else {
            scriptFind("start", find);
        }
    }

    private void scriptFind(String op, String term) {
        evaluateJavaScript(PageScripts.find(op, term), json -> {
            WebView.FindListener listener = mFindListener;
            if (listener == null || json == null || "clear".equals(op)) return;
            try {
                JSONObject r = new JSONObject(json);
                int active = r.optInt("active", -1);
                listener.onFindResultReceived(Math.max(0, active), r.optInt("count"), true);
            } catch (Exception e) {
                // not a result
            }
        });
    }

    @Override
    public boolean showFindDialog(String text, boolean showIme) {
        return false;
    }

    @Override
    public void clearMatches() {
        mFindTerm = null;
        if (mHost == null) return;
        if (mNativeFind) {
            mHost.find(WebView2Host.FIND_STOP, "", false, false);
        } else {
            scriptFind("clear", "");
        }
    }

    @Override
    public void documentHasImages(Message response) {
        if (response != null) {
            response.arg1 = 0;
            response.sendToTarget();
        }
    }

    @Override
    public void setWebViewClient(WebViewClient client) {
        mClient = client != null ? client : new WebViewClient();
        Class<?> c = mClient.getClass();
        mOverridesNavigation = overrides(c, "shouldOverrideUrlLoading", WebView.class,
                WebResourceRequest.class)
                || overrides(c, "shouldOverrideUrlLoading", WebView.class, String.class);
        boolean intercepts = overrides(c, "shouldInterceptRequest", WebView.class,
                WebResourceRequest.class)
                || overrides(c, "shouldInterceptRequest", WebView.class, String.class);
        if (intercepts != mInterceptsRequests) {
            mInterceptsRequests = intercepts;
            applySettings();
        }
    }

    private static boolean overrides(Class<?> c, String name, Class<?>... params) {
        try {
            return c.getMethod(name, params).getDeclaringClass() != WebViewClient.class;
        } catch (NoSuchMethodException e) {
            return false;
        }
    }

    @Override
    public WebViewClient getWebViewClient() {
        return mClient;
    }

    @Override
    public WebViewRenderProcess getWebViewRenderProcess() {
        return null;
    }

    @Override
    public void setWebViewRenderProcessClient(Executor executor,
            WebViewRenderProcessClient client) {
    }

    @Override
    public WebViewRenderProcessClient getWebViewRenderProcessClient() {
        return null;
    }

    @Override
    public void setDownloadListener(DownloadListener listener) {
        mDownloadListener = listener;
    }

    @Override
    public void setWebChromeClient(WebChromeClient client) {
        mChrome = client;
    }

    @Override
    public WebChromeClient getWebChromeClient() {
        return mChrome;
    }

    @Override
    @SuppressWarnings("deprecation")
    public void setPictureListener(WebView.PictureListener listener) {
    }

    @Override
    public void addJavascriptInterface(Object obj, String interfaceName) {
        if (obj == null || interfaceName == null) return;
        mInterfaces.put(interfaceName, obj);
        updateDocumentScript();
    }

    @Override
    public void removeJavascriptInterface(String interfaceName) {
        if (interfaceName == null) return;
        mInterfaces.remove(interfaceName);
        updateDocumentScript();
    }

    @Override
    public WebMessagePort[] createWebMessageChannel() {
        return GesherWebMessagePort.pair();
    }

    /**
     * A message event on the page's window (PageScripts.PORTS), with the message's ports as
     * MessagePorts of the page; targetOrigin "*" (or empty) means any page.
     */
    @Override
    public void postMessageToMainFrame(WebMessage message, Uri targetOrigin) {
        if (message == null) return;
        String origin = targetOrigin == null || Uri.EMPTY.equals(targetOrigin)
                || "*".equals(targetOrigin.toString()) ? "*" : webView2Origin(targetOrigin);
        WebMessagePort[] ports = message.getPorts();
        if (ports != null) ports = ports.clone();
        synchronized (mPagePorts) {
            if (mHost == null || mDestroyed) return;
            try {
                JSONObject m = new JSONObject();
                m.put("gesher", "post");
                WebMessagePayload.write(m, message);
                m.put("origin", origin);
                m.put("ports", transfer(ports));
                mHost.postWebMessage(m.toString());
            } catch (org.json.JSONException e) {
                throw new IllegalStateException(e);
            }
        }
        flushTransferredPorts(ports);
    }

    /** "scheme://host[:port]" as the page sees it (file: pages are FileUrls' origin). */
    private static String webView2Origin(Uri origin) {
        String s = origin.toString();
        if (s.startsWith("file:")) return FileUrls.toWebView2("file:///").replaceAll("/+$", "");
        return s.replaceAll("/+$", "");
    }

    /** The ports go to this WebView's page: their ids. */
    private JSONArray transfer(WebMessagePort[] ports) {
        JSONArray ids = new JSONArray();
        if (ports == null) return ids;
        for (GesherWebMessagePort port : GesherWebMessagePort.transferToPage(ports, this)) {
            mPagePorts.put(port.mId, port);
            ids.put(port.mId);
        }
        return ids;
    }

    private static void flushTransferredPorts(WebMessagePort[] ports) {
        if (ports == null) return;
        for (WebMessagePort port : ports) ((GesherWebMessagePort) port).flushToPage();
    }

    /** The app posts to the end that is in the page (GesherWebMessagePort). */
    void postToPagePort(GesherWebMessagePort port, WebMessage message) {
        boolean sent = false;
        WebMessagePort[] ports = message.getPorts();
        if (ports != null) ports = ports.clone();
        // Serialize admission with page close/navigation/destruction. The port
        // graph lock is only used by the ownership checks and transfer itself;
        // no backend call holds it. A flush snapshot is not proof of liveness.
        synchronized (mPagePorts) {
            WebView2Host host = mHost;
            if (host != null && !mDestroyed && mPagePorts.get(port.mId) == port
                    && port.isOwnedByPage(this)) {
                try {
                    JSONObject m = new JSONObject();
                    m.put("gesher", "port");
                    m.put("id", port.mId);
                    WebMessagePayload.write(m, message);
                    m.put("ports", transfer(ports));
                    host.postWebMessage(m.toString());
                    sent = true;
                } catch (org.json.JSONException e) {
                    throw new IllegalStateException(e);
                }
            }
        }
        if (sent) flushTransferredPorts(ports);
        else GesherWebMessagePort.discardMessage(message);
    }

    void closePagePort(GesherWebMessagePort port) {
        boolean removed;
        synchronized (mPagePorts) {
            removed = mPagePorts.remove(port.mId, port);
        }
        port.pageGone();
        synchronized (mPagePorts) {
            WebView2Host host = mHost;
            if (removed && host != null && !mDestroyed) {
                host.postWebMessage("{\"gesher\":\"close\",\"id\":" + JSONObject.quote(port.mId) + "}");
            }
        }
    }

    /** Remove the old page's registry before disposing its queued ownership. */
    private void retirePagePorts() {
        GesherWebMessagePort[] ports;
        synchronized (mPagePorts) {
            ports = mPagePorts.values().toArray(new GesherWebMessagePort[0]);
            mPagePorts.clear();
        }
        for (GesherWebMessagePort port : ports) port.pageGone();
    }

    /**
     * Admit page-originated transfers atomically with document retirement. The
     * parent must still belong to this page, and every newly offered transport
     * id must be fresh. Route only after releasing the provider lock: the peer
     * may now be owned by another WebView.
     */
    private void receivePagePortMessage(JSONObject message) {
        GesherWebMessagePort parent;
        WebMessage incoming;
        synchronized (mPagePorts) {
            JSONArray offered = message.optJSONArray("ports");
            try {
                if (message.has("ports") && offered == null) {
                    throw new org.json.JSONException("Invalid message port transfer list");
                }
                String[] ids = new String[offered == null ? 0 : offered.length()];
                java.util.HashSet<String> seen = new java.util.HashSet<>();
                for (int i = 0; i < ids.length; i++) {
                    Object value = offered.get(i);
                    if (!(value instanceof String) || !pageTransferId((String) value)
                            || !seen.add((String) value) || mPagePorts.containsKey(value)) {
                        throw new org.json.JSONException("Invalid or reused message port id");
                    }
                    ids[i] = (String) value;
                }
                incoming = WebMessagePayload.read(message);
                parent = mPagePorts.get(message.optString("gesherPort", ""));
                if (mHost == null || mDestroyed || parent == null
                        || !parent.isOwnedByPage(this)) {
                    rejectPageTransfers(offered);
                    return;
                }
                WebMessagePort[] received = new WebMessagePort[ids.length];
                for (int i = 0; i < ids.length; i++) {
                    GesherWebMessagePort[] pair = GesherWebMessagePort.pairFromPage(ids[i], this);
                    received[i] = pair[0];
                    mPagePorts.put(ids[i], pair[1]);
                }
                if (received.length != 0) incoming = WebMessagePayload.withPorts(incoming, received);
            } catch (org.json.JSONException invalid) {
                rejectPageTransfers(offered);
                return;
            }
        }
        // Navigation/close can win after admission. fromPage then retires the
        // newly received endpoints through the ordinary undelivered-message path.
        parent.fromPage(incoming);
    }

    private static boolean pageTransferId(String id) {
        return id.matches("page:[0-9a-f]{32}:[1-9][0-9]{0,15}");
    }

    /** mPagePorts is held. Never let a rejected offer close an existing owner. */
    private void rejectPageTransfers(JSONArray offered) {
        if (offered == null || mHost == null || mDestroyed) return;
        java.util.HashSet<String> closed = new java.util.HashSet<>();
        for (int i = 0; i < offered.length(); i++) {
            Object value = offered.opt(i);
            if (!(value instanceof String)) continue;
            String id = (String) value;
            if (pageTransferId(id) && !mPagePorts.containsKey(id) && closed.add(id)) {
                mHost.postWebMessage("{\"gesher\":\"close\",\"id\":" + JSONObject.quote(id) + "}");
            }
        }
    }

    @Override
    public WebSettings getSettings() {
        return mSettings;
    }

    @Override
    public void setMapTrackballToArrowKeys(boolean setMap) {
    }

    @Override
    public void flingScroll(int vx, int vy) {
    }

    @Override
    public View getZoomControls() {
        return null;
    }

    @Override
    public boolean canZoomIn() {
        return false;
    }

    @Override
    public boolean canZoomOut() {
        return false;
    }

    @Override
    public boolean zoomBy(float zoomFactor) {
        return false;
    }

    @Override
    public boolean zoomIn() {
        return false;
    }

    @Override
    public boolean zoomOut() {
        return false;
    }

    @Override
    public void dumpViewHierarchyWithProperties(BufferedWriter out, int level) {
    }

    @Override
    public View findHierarchyView(String className, int hashCode) {
        return null;
    }

    @Override
    public void setRendererPriorityPolicy(int rendererRequestedPriority,
            boolean waivedWhenNotVisible) {
    }

    @Override
    public int getRendererRequestedPriority() {
        return WebView.RENDERER_PRIORITY_IMPORTANT;
    }

    @Override
    public boolean getRendererPriorityWaivedWhenNotVisible() {
        return false;
    }

    @Override
    public ViewDelegate getViewDelegate() {
        return this;
    }

    @Override
    public ScrollDelegate getScrollDelegate() {
        return this;
    }

    @Override
    public void notifyFindDialogDismissed() {
    }

    // ---- Where the WebView is ----

    private void addListeners() {
        ViewTreeObserver o = mView.getViewTreeObserver();
        o.addOnPreDrawListener(mPreDraw);
        o.addOnScrollChangedListener(mScrolled);
        o.addOnGlobalLayoutListener(mLaidOut);
    }

    private void removeListeners() {
        ViewTreeObserver o = mView.getViewTreeObserver();
        o.removeOnPreDrawListener(mPreDraw);
        o.removeOnScrollChangedListener(mScrolled);
        o.removeOnGlobalLayoutListener(mLaidOut);
    }

    /** Moves the WebView2 window to the view's place in its Win32 window (if it moved). */
    private void updateBounds() {
        WebView2Host host = mHost;
        if (host == null || mDestroyed || !mAttached) return;
        int depth = mBoundsDepth++;
        long completion = mBoundsCompletion;
        try {
            BoundsScratch bounds = depth < mBoundsScratch.length ? mBoundsScratch[depth] : null;
            if (bounds == null) {
                bounds = new BoundsScratch();
                if (depth < mBoundsScratch.length) mBoundsScratch[depth] = bounds;
            }
            long hwnd = GesherWebView.hwndOf(mView);
            mView.getLocationInWindow(bounds.location);
            int x = bounds.location[0], y = bounds.location[1];
            int w = mView.getWidth(), h = mView.getHeight();
            Rect clip = bounds.clip;
            boolean visible = hwnd != 0 && mView.isShown()
                    && mView.getWindowVisibility() == View.VISIBLE
                    && mView.getGlobalVisibleRect(clip);
            if (!visible) clip.setEmpty();
            bounds.holeCount = 0;
            bounds.shapeLength = 0;
            // Keep the complete scan: Z, alpha, outline, clipping and animation may
            // change without layout/scroll notifications, including inside callbacks.
            View fullCover;
            try {
                if (visible) findHoles(bounds);
                fullCover = bounds.fullCover;
            } finally {
                bounds.fullCover = null;
            }
            // Only a completed nested pass supersedes this collection. A failed
            // nested getter can be recovered by the outline provider or addShape's
            // fallback; it must not suppress the still-valid outer result. Keep an
            // earlier deeper completion even if its caller subsequently fails.
            if (completion != mBoundsCompletion || mHost != host || mDestroyed || !mAttached) return;
            int clipWidth = clip.width(), clipHeight = clip.height();
            boolean sameHoles = sameShapes(bounds.holes, bounds.shapeLength, mPlacedHoles);
            if (mPlacedOnce && mPlaced[0] == hwnd && mPlaced[1] == x && mPlaced[2] == y
                    && mPlaced[3] == w && mPlaced[4] == h && mPlaced[5] == clip.left
                    && mPlaced[6] == clip.top && mPlaced[7] == clipWidth
                    && mPlaced[8] == clipHeight && mPlaced[9] == (visible ? 1 : 0)
                    && sameHoles) {
                // An unchanged result is a valid completed collection too.
                mBoundsCompletion++;
                return;
            }
            int[] holes = mPlacedHoles;
            if (!sameHoles) {
                // Only a changed shape set needs an exact-length JNI snapshot. Keep
                // the previous snapshot for a placement-only change and stable frames.
                holes = bounds.shapeLength == 0 ? NO_SHAPES
                        : Arrays.copyOf(bounds.holes, bounds.shapeLength);
                StringBuilder what = new StringBuilder();
                what.append(bounds.holeCount).append(" view(s) over the WebView cut out of its window");
                for (int i = 0; i + 6 < holes.length; i += 7 + 2 * holes[i + 6]) {
                    what.append(i == 0 ? ": " : "; ").append(shapeName(holes[i])).append(' ')
                            .append(holes[i + 1]).append(',').append(holes[i + 2]).append('-')
                            .append(holes[i + 3]).append(',').append(holes[i + 4]);
                }
                if (fullCover != null) {
                    what.append(" | full-cover candidate: ").append(describeFullCover(fullCover));
                }
                String line = what.toString();
                if (!line.equals(mPlacedHolesLog)) GesherWebView.log(line);
                mPlacedHolesLog = line;
            }
            mPlaced[0] = hwnd;
            mPlaced[1] = x;
            mPlaced[2] = y;
            mPlaced[3] = w;
            mPlaced[4] = h;
            mPlaced[5] = clip.left;
            mPlaced[6] = clip.top;
            mPlaced[7] = clipWidth;
            mPlaced[8] = clipHeight;
            mPlaced[9] = visible ? 1 : 0;
            mPlacedHoles = holes;
            mPlacedOnce = true;
            // nSetBounds copies the records before returning; neither native work nor
            // later Java collections retain mutable collection scratch.
            host.setBounds(hwnd, x, y, w, h, clip.left, clip.top, clipWidth, clipHeight,
                    visible, holes.length > 0 ? holes : null);
            mBoundsCompletion++;
            if (GesherWebView.DEBUG) {
                GesherWebView.log("bounds: hwnd 0x" + Long.toHexString(hwnd) + " view "
                        + x + "," + y + " " + w + "x" + h + ", visible "
                        + (visible ? clip.toShortString() : "no"));
            }
        } finally {
            if (depth > 0 && depth < mBoundsScratch.length && mBoundsScratch[depth] != null
                    && mBoundsScratch[depth].holes.length > MAX_RETAINED_NESTED_SHAPE_INTS) {
                mBoundsScratch[depth] = null;
            }
            mBoundsDepth--;
        }
    }

    private static boolean sameShapes(int[] scratch, int length, int[] placed) {
        if (length != placed.length) return false;
        for (int i = 0; i < length; i++) {
            if (scratch[i] != placed[i]) return false;
        }
        return true;
    }

    /**
     * The views drawn over the WebView (a floating action button, a snackbar): the WebView2
     * window is a child window above the app's surface, so these places are cut out of it
     * and the app's pixels show there, and the app's window gets the input there. Siblings
     * after the WebView's branch (or with a higher Z) in each ancestor, down to views with a
     * background or without children. A passive transparent view (isPassiveTransparentView:
     * exactly a View, FrameLayout or Space that draws nothing and takes no input: no
     * background or exactly a transparent ColorDrawable, no tint, foreground, listener,
     * overlay, touch delegate, animation, scroll bars, Z, tooltip or pointer icon, not
     * clickable, long-clickable, context-clickable, focusable or focused) is not cut out
     * when every container between it and the WebView's ancestor is itself passive (none,
     * for that ancestor's own children): the WebView keeps its pixels and its mouse, touch
     * and pen input there, as Android passes such a view's touches on to the views below
     * it. Inside any other container (a custom ViewGroup, a ConstraintLayout) a passive
     * view is cut out, as that container can still take the touch or draw over the area.
     * A passive FrameLayout is descended into; past the depth limit it is cut out whole.
     * The first cut-out view that covers the WebView's whole visible rectangle is logged
     * by class with its drawing and input state.
     */
    private void findHoles(BoundsScratch bounds) {
        // The WebView's own outline and its ancestors' when they clip to it (rounded
        // corners): the WebView2 window keeps only that shape.
        for (View v = mView; v != null; ) {
            if (v.getClipToOutline()) addShape(v, true, bounds);
            android.view.ViewParent p = v.getParent();
            v = p instanceof View ? (View) p : null;
        }
        View child = mView;
        android.view.ViewParent parent = mView.getParent();
        while (parent instanceof ViewGroup) {
            ViewGroup g = (ViewGroup) parent;
            int index = g.indexOfChild(child);
            float z = child.getZ();
            for (int i = 0; i < g.getChildCount(); i++) {
                View v = g.getChildAt(i);
                if (v == child) continue;
                float vz = v.getZ();
                if (vz > z || (i > index && vz >= z)) addHoles(v, 0, true, bounds);
            }
            child = g;
            parent = g.getParent();
        }
    }

    // Only skip framework views whose visual and input state is known to be empty.
    // Custom drawing, input listeners and unknown state retain the existing behavior.
    private static final java.lang.reflect.Field VIEW_LISTENER_INFO = optionalViewField("mListenerInfo");
    private static final java.lang.reflect.Field VIEW_OVERLAY = optionalViewField("mOverlay");

    private static java.lang.reflect.Field optionalViewField(String name) {
        try {
            java.lang.reflect.Field field = View.class.getDeclaredField(name);
            field.setAccessible(true);
            return field;
        } catch (ReflectiveOperationException | RuntimeException e) {
            return null;
        }
    }

    private static boolean isPassiveTransparentView(View v) {
        Class<?> type = v.getClass();
        if (type != View.class && type != android.widget.FrameLayout.class
                && type != android.widget.Space.class) return false;
        // A tint (the view's backgroundTint or the drawable's own) can draw over a
        // transparent color: ColorDrawable then reports itself as not transparent.
        Drawable background = v.getBackground();
        if (v.getBackgroundTintList() != null) return false;
        if (background != null && (background.getClass() != android.graphics.drawable.ColorDrawable.class
                || background.getAlpha() != 0 || background.getColorFilter() != null
                || background.getOpacity() != android.graphics.PixelFormat.TRANSPARENT)) return false;
        if (v.getForeground() != null || v.isClickable() || v.isLongClickable()
                || v.isContextClickable() || v.isFocusable() || v.isFocused()
                || v.getTouchDelegate() != null || v.getAnimation() != null
                || v.getZ() != 0f || v.isHorizontalScrollBarEnabled()
                || v.isVerticalScrollBarEnabled()) return false;
        // A tooltip makes View.onTouchEvent consume the touch (and hover shows it);
        // a pointer icon means the app expects the cursor over this view.
        if (v.getTooltipText() != null || v.getPointerIcon() != null) return false;
        // Inspect without allocating listener or overlay state. Fail closed if
        // the framework fields are not available.
        if (VIEW_LISTENER_INFO == null || VIEW_OVERLAY == null) return false;
        try {
            return VIEW_LISTENER_INFO.get(v) == null && VIEW_OVERLAY.get(v) == null;
        } catch (IllegalAccessException | RuntimeException e) {
            return false;
        }
    }

    private static String describeFullCover(View v) {
        Drawable bg = v.getBackground();
        Drawable fg = v.getForeground();
        return v.getClass().getName()
                + " background=" + (bg == null ? "none" : bg.getClass().getName())
                + (bg != null && bg.getClass() == android.graphics.drawable.ColorDrawable.class
                    ? " backgroundAlpha=" + bg.getAlpha() : "")
                + " foreground=" + (fg == null ? "none" : fg.getClass().getName())
                + " alpha=" + v.getAlpha() + " z=" + v.getZ()
                + " willNotDraw=" + v.willNotDraw() + " clickable=" + v.isClickable()
                + " focusable=" + v.isFocusable()
                + " children=" + (v instanceof ViewGroup ? ((ViewGroup) v).getChildCount() : 0);
    }

    // passThrough: every container between v and the WebView's ancestors is passive (true
    // for the ancestors' own children, whose parent already lets the WebView's input
    // through). Any other container can intercept the touch or draw over a passive child.
    private void addHoles(View v, int depth, boolean passThrough, BoundsScratch bounds) {
        if (v.getVisibility() != View.VISIBLE || v.getAlpha() <= 0f || bounds.holeCount >= 32) return;
        if (!v.getGlobalVisibleRect(bounds.holeRect) || !Rect.intersects(bounds.holeRect, bounds.clip)) return;
        // A view counts as passive only where its container lets input through; elsewhere a
        // transparent-background FrameLayout is cut out whole, as a drawn background is.
        boolean passive = passThrough && isPassiveTransparentView(v);
        if (v instanceof ViewGroup && (v.getBackground() == null || passive)
                && ((ViewGroup) v).getChildCount() > 0) {
            if (depth < 16) {
                ViewGroup g = (ViewGroup) v;
                for (int i = 0; i < g.getChildCount(); i++) {
                    addHoles(g.getChildAt(i), depth + 1, passive, bounds);
                }
                return;
            }
            passive = false;
        }
        if (passive) return;
        int before = bounds.shapeLength;
        addShape(v, false, bounds);
        if (bounds.shapeLength > before && bounds.fullCover == null
                && bounds.holeRect.contains(bounds.clip)) {
            bounds.fullCover = v;
        }
        bounds.holeCount++;
    }

    private String mPlacedHolesLog = "";

    private static String shapeName(int kind) {
        switch (kind) {
            case WebView2Host.HOLE_ROUND_RECT: return "round rect";
            case WebView2Host.HOLE_OVAL: return "oval";
            case WebView2Host.HOLE_POLYGON: return "polygon";
            case WebView2Host.CLIP_ROUND_RECT: return "clipped to a round rect";
            case WebView2Host.CLIP_OVAL: return "clipped to an oval";
            case WebView2Host.CLIP_POLYGON: return "clipped to a polygon";
            default: return "rect";
        }
    }

    private static final class BoundsScratch {
        final int[] location = new int[2];
        final int[] shapeLocation = new int[2];
        final Rect clip = new Rect();
        final Rect holeRect = new Rect();
        View fullCover;
        final android.graphics.Outline outline = new android.graphics.Outline();
        final Rect outlineRect = new Rect();
        final android.graphics.RectF pathBounds = new android.graphics.RectF();
        int[] holes = NO_SHAPES;
        int holeCount;
        int shapeLength;
    }

    /**
     * A view's shape in window coordinates (WebView2Host.setBounds' records): its outline
     * (ViewOutlineProvider: a round button is an oval or a round rect, a path is a polygon),
     * else its visible rectangle. Scale and rotation of the view are not applied.
     */
    private void addShape(View v, boolean clip, BoundsScratch bounds) {
        int[] at = bounds.shapeLocation;
        v.getLocationInWindow(at);
        android.graphics.Outline outline = bounds.outline;
        outline.setEmpty();
        android.view.ViewOutlineProvider provider = v.getOutlineProvider();
        try {
            if (provider != null && v.getWidth() > 0 && v.getHeight() > 0) {
                // The background's bounds are set when the view first draws, which may
                // come after this (pre-draw): as View.drawBackground sets them.
                android.graphics.drawable.Drawable bg = v.getBackground();
                if (bg != null && bg.getBounds().isEmpty()) bg.setBounds(0, 0, v.getWidth(), v.getHeight());
                provider.getOutline(v, outline);
            }
        } catch (RuntimeException e) {
            outline.setEmpty();
        }
        int kind = clip ? -1 : WebView2Host.HOLE_RECT;
        int radius = 0;
        float[] points = null;
        Rect r = bounds.outlineRect;
        if (!outline.isEmpty() && outline.getRect(r)) {
            r.offset(at[0], at[1]);
            float rad = outline.getRadius();
            radius = Math.max(0, Math.round(rad));
            if (radius > 0) {
                boolean oval = radius * 2 >= Math.min(r.width(), r.height());
                kind = clip ? (oval ? WebView2Host.CLIP_OVAL : WebView2Host.CLIP_ROUND_RECT)
                        : (oval ? WebView2Host.HOLE_OVAL : WebView2Host.HOLE_ROUND_RECT);
                if (oval && r.width() != r.height()) {
                    // A pill: a round rect with the short side's radius.
                    kind = clip ? WebView2Host.CLIP_ROUND_RECT : WebView2Host.HOLE_ROUND_RECT;
                    radius = Math.min(r.width(), r.height()) / 2;
                } else if (oval) {
                    radius = r.width() / 2;
                }
            }
        } else if (!outline.isEmpty() && outline.mMode == android.graphics.Outline.MODE_PATH
                && outline.mPath != null) {
            try {
                points = outline.mPath.approximate(0.5f);
            } catch (RuntimeException | UnsatisfiedLinkError e) {
                points = null;
            }
            android.graphics.RectF pathBounds = bounds.pathBounds;
            outline.mPath.computeBounds(pathBounds, true);
            r.set((int) Math.floor(pathBounds.left) + at[0], (int) Math.floor(pathBounds.top) + at[1],
                    (int) Math.ceil(pathBounds.right) + at[0], (int) Math.ceil(pathBounds.bottom) + at[1]);
            if (points != null && points.length >= 9) {
                kind = clip ? WebView2Host.CLIP_POLYGON : WebView2Host.HOLE_POLYGON;
            } else {
                points = null;
            }
        } else {
            if (clip) return;  // nothing to keep but the rectangle
            r.set(bounds.holeRect);
        }
        if (kind == -1) return;  // a clip to a plain rectangle: the clip rect does it
        if (kind == WebView2Host.HOLE_RECT) {
            r.intersect(bounds.holeRect);
            r.intersect(bounds.clip);
        }
        int n = points != null ? points.length / 3 : 0;
        int need = bounds.shapeLength + 7 + 2 * n;
        if (bounds.holes.length < need) {
            bounds.holes = Arrays.copyOf(bounds.holes, Math.max(need, bounds.holes.length * 2));
        }
        int[] holes = bounds.holes;
        int i = bounds.shapeLength;
        holes[i++] = kind;
        holes[i++] = r.left;
        holes[i++] = r.top;
        holes[i++] = r.right;
        holes[i++] = r.bottom;
        holes[i++] = radius;
        holes[i++] = n;
        for (int k = 0; k < n; k++) {
            holes[i++] = Math.round(points[k * 3 + 1]) + at[0];
            holes[i++] = Math.round(points[k * 3 + 2]) + at[1];
        }
        bounds.shapeLength = i;
    }

    // ---- ViewDelegate ----

    @Override
    public boolean shouldDelayChildPressedState() {
        return false;
    }

    @Override
    public void onProvideVirtualStructure(android.view.ViewStructure structure) {
    }

    @Override
    public AccessibilityNodeProvider getAccessibilityNodeProvider() {
        // The page's nodes from WebView2's UI Automation tree (ADR 0058).
        if (mHost == null) return null;
        if (mAccessibility == null) mAccessibility = new WebViewAccessibility(this);
        return mAccessibility;
    }

    private WebViewAccessibility mAccessibility;

    @Override
    public void onInitializeAccessibilityNodeInfo(AccessibilityNodeInfo info) {
    }

    @Override
    public void onInitializeAccessibilityEvent(AccessibilityEvent event) {
    }

    @Override
    public boolean performAccessibilityAction(int action, Bundle arguments) {
        return mAccess.super_performAccessibilityAction(action, arguments);
    }

    @Override
    public void setOverScrollMode(int mode) {
    }

    @Override
    public void setScrollBarStyle(int style) {
    }

    @Override
    public void onDrawVerticalScrollBar(Canvas canvas, Drawable scrollBar, int l, int t, int r,
            int b) {
    }

    @Override
    public void onOverScrolled(int scrollX, int scrollY, boolean clampedX, boolean clampedY) {
    }

    @Override
    public void onWindowVisibilityChanged(int visibility) {
        updateBounds();
    }

    @Override
    public void onDraw(Canvas canvas) {
        // WebView2 draws in its own window over this view.
    }

    @Override
    public void setLayoutParams(ViewGroup.LayoutParams layoutParams) {
        mAccess.super_setLayoutParams(layoutParams);
    }

    @Override
    public boolean performLongClick() {
        return mAccess.super_performLongClick();
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        settingsChanged();
    }

    @Override
    public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
        return null;
    }

    @Override
    public boolean onDragEvent(DragEvent event) {
        return false;
    }

    @Override
    public boolean onKeyMultiple(int keyCode, int repeatCount, KeyEvent event) {
        return false;
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        return false;
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        return false;
    }

    @Override
    public void onAttachedToWindow() {
        mAttached = true;
        mPlacedOnce = false;
        addListeners();
        updateBounds();
    }

    @Override
    public void onDetachedFromWindow() {
        mAttached = false;
        removeListeners();
        mPlacedOnce = false;
        if (mHost != null && !mDestroyed) {
            // Out of the window before it goes (bounded: never wait on the WebView thread
            // for long).
            CountDownLatch parked = new CountDownLatch(1);
            mParked = parked;
            mHost.park(1);
            try {
                parked.await(1, TimeUnit.SECONDS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    @Override
    public void onVisibilityChanged(View changedView, int visibility) {
        updateBounds();
    }

    @Override
    public void onWindowFocusChanged(boolean hasWindowFocus) {
    }

    @Override
    public void onFocusChanged(boolean focused, int direction, Rect previouslyFocusedRect) {
        if (mHost != null) mHost.run(focused ? WebView2Host.FOCUS : WebView2Host.BLUR);
    }

    @Override
    public boolean setFrame(int left, int top, int right, int bottom) {
        return mAccess.super_setFrame(left, top, right, bottom);
    }

    @Override
    public void onSizeChanged(int w, int h, int ow, int oh) {
        updateBounds();
    }

    @Override
    public void onScrollChanged(int l, int t, int oldl, int oldt) {
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        return mAccess.super_dispatchKeyEvent(event);
    }

    @Override
    public boolean onTouchEvent(MotionEvent ev) {
        // Input over the WebView reaches WebView2's window directly.
        return false;
    }

    @Override
    public boolean onHoverEvent(MotionEvent event) {
        return mAccess.super_onHoverEvent(event);
    }

    @Override
    public boolean onGenericMotionEvent(MotionEvent event) {
        return mAccess.super_onGenericMotionEvent(event);
    }

    @Override
    public boolean onTrackballEvent(MotionEvent ev) {
        return false;
    }

    @Override
    public boolean requestFocus(int direction, Rect previouslyFocusedRect) {
        return mAccess.super_requestFocus(direction, previouslyFocusedRect);
    }

    @Override
    public void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int w = View.getDefaultSize(0, widthMeasureSpec);
        int h = View.MeasureSpec.getMode(heightMeasureSpec) == View.MeasureSpec.UNSPECIFIED
                ? Math.round(mContentHeight * mContext.getResources().getDisplayMetrics().density)
                : View.getDefaultSize(0, heightMeasureSpec);
        mAccess.setMeasuredDimension(w, h);
    }

    @Override
    public boolean requestChildRectangleOnScreen(View child, Rect rect, boolean immediate) {
        return false;
    }

    @Override
    public void setBackgroundColor(int color) {
        if (mHost != null) mHost.setBackground(color);
    }

    @Override
    public void setLayerType(int layerType, Paint paint) {
    }

    @Override
    public void preDispatchDraw(Canvas canvas) {
    }

    @Override
    public void onStartTemporaryDetach() {
    }

    @Override
    public void onFinishTemporaryDetach() {
    }

    @Override
    public void onActivityResult(int requestCode, int resultCode, Intent data) {
    }

    @Override
    public Handler getHandler(Handler originalHandler) {
        return originalHandler;
    }

    @Override
    public View findFocus(View originalFocusedView) {
        return originalFocusedView;
    }

    // ---- ScrollDelegate ----

    @Override
    public int computeHorizontalScrollRange() {
        return mView.getWidth();
    }

    @Override
    public int computeHorizontalScrollOffset() {
        return 0;
    }

    @Override
    public int computeVerticalScrollRange() {
        return mView.getHeight();
    }

    @Override
    public int computeVerticalScrollOffset() {
        return 0;
    }

    @Override
    public int computeVerticalScrollExtent() {
        return mView.getHeight();
    }

    @Override
    public void computeScroll() {
        mAccess.super_computeScroll();
    }

    // ---- WebView2Host.Client (the WebView thread) ----

    @Override
    public void onEvent(int type, long id, int arg, String a, String b, String c, byte[] bytes) {
        if (type == WebView2Host.EVENT_PAGE_STARTED) {
            mBridgeDispatcher.navigationStarted();
            // arg 1: WebView2Host took it for one of the WebView's own loads.
            boolean own = arg == 1 || mStartingApi;
            mStartingApi = false;
            if (arg == 1) mApiNavigations.started(a, number(b));
            PendingData published = mPendingData.get();
            if (TRACE_NAVIGATION) traceNavigation("event=start-before nav=" + id
                    + " handed=" + number(b) + " native-own=" + (arg == 1) + " own=" + own
                    + " published=" + (published != null ? published.number : 0)
                    + " armed=" + (published != null && published.answer.get())
                    + " matches=" + (published != null
                            && published.url.equals(ApiNavigations.document(a))));
            // b is the last API load handed to WebView2 before this navigation's
            // callback. A newer document may already be published by the Looper
            // (including inside shouldOverrideUrlLoading) while its Navigate is queued.
            // This older event can neither retire nor arm that newer document.
            if (published != null && published.number <= number(b)) {
                if (!own) {
                    mPendingData.compareAndSet(published, null);
                } else if (published.url.equals(ApiNavigations.document(a))) {
                    published.answer.set(true);
                }
            }
            if (TRACE_NAVIGATION) traceNavigation("event=start-after nav=" + id
                    + " published=" + (published != null ? published.number : 0)
                    + " retained=" + (published != null && mPendingData.get() == published)
                    + " armed=" + (published != null && published.answer.get()));
        } else if (type == WebView2Host.EVENT_FAILED && a != null && a.startsWith("Navigate ")) {
            int end = a.lastIndexOf(": ");
            if (end > "Navigate ".length()) {
                mApiNavigations.abandoned(a.substring("Navigate ".length(), end));
            }
        } else if (type == WebView2Host.EVENT_PAGE_FINISHED && arg != 14 /* OPERATION_CANCELED */) {
            // A main-frame navigation that was not superseded: the loads WebView2 had been
            // handed when it started (b) have started or never will. Another one issued
            // with the same URL is not left to take a later page navigation for its own.
            mApiNavigations.ended(number(b));
        } else if (type == WebView2Host.EVENT_SOURCE_CHANGED && arg == 0) {
            // A load within the same document (a fragment) raises no NavigationStarting;
            // the page's pushState/replaceState does not end a load (id: the last number
            // WebView2 had been handed).
            mApiNavigations.sameDocument(a, id);
        }
        if (TRACE_NAVIGATION && type == WebView2Host.EVENT_PAGE_FINISHED) {
            traceNavigation("event=finished http=" + id + " status=" + arg
                    + " handed=" + number(b) + " retire-requested=" + (arg != 14));
        }
        if (fileOriginEvent(type, id, arg, a, b)) return;
        if (type == WebView2Host.EVENT_PARKED) {
            CountDownLatch parked = mParked;
            if (parked != null) parked.countDown();
            return;
        }
        if (type == WebView2Host.EVENT_SCRIPT_RESULT || type == WebView2Host.EVENT_CAPTURE
                || type == WebView2Host.EVENT_DEVTOOLS_RESULT) {
            // A thread waits for it (capturePicture, findAll): not through the UI thread,
            // which may be the one waiting.
            Sync sync = mSync.remove(id);
            if (sync != null) {
                sync.hresult = arg;
                sync.text = a;
                sync.bytes = bytes;
                sync.done.countDown();
                return;
            }
        }
        mUi.post(() -> handleEvent(type, id, arg, a, b, c, bytes));
    }

    @Override
    public boolean usesAuthBroker() {
        return true;
    }

    /** The native host's reason code for an unavailable auth bridge, as log text. */
    private static String nativeAuthUnavailable(String json) {
        String reason;
        try { reason = new JSONObject(json).optString("reason"); }
        catch (org.json.JSONException | RuntimeException malformed) { reason = ""; }
        switch (reason) {
            case "setup-timeout": return "extension setup not finished within 15 s";
            case "process-failed": return "WebView2 process failed";
            default: return "native WebView host reported it unavailable";
        }
    }

    @Override
    public int onNetworkEvent(String event, String json) {
        if (event.equals("auth-stop")) { mAuthBridge.stop(); return 1; }
        if (event.equals("auth-destroy")) { mAuthBridge.close(); return 1; }
        if (event.equals("auth-unavailable")) { mAuthBridge.unavailable(nativeAuthUnavailable(json)); return 1; }
        if (event.equals("initialize")) return mNetworkErrors.initialize(json) ? 1 : 0;
        if (event.equals("clear")) { mNetworkErrors.clear(); return 1; }
        try {
            NetworkNavigationErrors.Result result = mNetworkErrors.event(event, json);
            if (result != null) mUi.post(() -> reportNetworkFailure(result));
            return result != null && result.limited ? 2 : 1;
        } catch (IllegalArgumentException e) {
            // Do not print protocol JSON or parse exception text: it may contain credentials.
            mNetworkErrors.clear();
            return 0;
        }
    }

    private void reportNetworkFailure(NetworkNavigationErrors.Result failure) {
        if (mDestroyed) return;
        String url = FileUrls.fromWebView2(failure.url);
        if (!failure.canceled) {
            Request request = new Request(url, failure.mainFrame, false, false, failure.method, null);
            String description = failure.error;
            final int code = networkErrorCode(description);
            mClient.onReceivedError(mView, request, new WebResourceError() {
                @Override public int getErrorCode() { return code; }
                @Override public CharSequence getDescription() { return description; }
            });
        }
    }

    private static int networkErrorCode(String error) {
        if (error.equals("net::ERR_INSUFFICIENT_RESOURCES")) return WebViewClient.ERROR_TOO_MANY_REQUESTS;
        for (int status = 0; status <= 18; status++) {
            if (error.equals("net::" + errorName(status)) || error.equals(errorName(status))) {
                return errorCode(status);
            }
        }
        if (error.startsWith("net::ERR_CERT_")) return WebViewClient.ERROR_FAILED_SSL_HANDSHAKE;
        return WebViewClient.ERROR_IO;
    }

    @Override
    public boolean onNavigationStarting(String url, boolean userInitiated, boolean redirect, long handed) {
        final long generation = mNavigationGeneration.incrementAndGet();
        // WebView2Host knows one outstanding load of the WebView's own at a time; a second
        // one issued before the first started reaches here too. Android does not ask the
        // app about either (a WebViewClient that takes its base URL would cancel the load).
        mStartingApi = !redirect && mApiNavigations.started(url, handed);
        if (TRACE_NAVIGATION) traceNavigation("event=classify handed=" + handed
                + " own=" + mStartingApi + " redirect=" + redirect + " user=" + userInitiated);
        if (mStartingApi) return false;
        String appUrl = FileUrls.fromWebView2(url);
        final String fallback = IntentFallback.httpUrl(appUrl);
        final boolean overrides = mOverridesNavigation;
        if (!overrides && fallback == null) return false;
        final WebViewClient client = mClient;
        FutureTask<Boolean> ask = new FutureTask<>(() -> {
            if (fallback != null && !canUseIntentFallback(generation)) return true;
            if (overrides && client.shouldOverrideUrlLoading(mView,
                    new Request(appUrl, true, redirect, userInitiated, "GET", null))) {
                GesherWebView.log("shouldOverrideUrlLoading took " + appUrl);
                return true;
            }
            if (fallback == null) return false;
            if (!canUseIntentFallback(generation)) return true;
            // This replacement is initiated by the page/runtime, so the app must
            // get its ordinary chance to handle the resolved HTTP(S) destination.
            if (overrides && client.shouldOverrideUrlLoading(mView,
                    new Request(fallback, true, true, userInitiated, "GET", null))) return true;
            if (canUseIntentFallback(generation)) {
                GesherWebView.log("intent: loading HTTP(S) fallback");
                // Stay in the same UI task: a second post could overtake a newer
                // app load or restart a navigation that the app already stopped.
                loadUrl(fallback);
            }
            return true;
        });
        if (!mUi.post(ask)) {
            ask.cancel(false);
            return false;
        }
        try {
            return ask.get(WAIT_FOR_UI_MS, TimeUnit.MILLISECONDS);
        } catch (Exception e) {
            ask.cancel(false);
            mNavigationGeneration.compareAndSet(generation, generation + 1);
            if (e instanceof InterruptedException) Thread.currentThread().interrupt();
            GesherWebView.log("shouldOverrideUrlLoading(" + appUrl + "): no answer (" + e
                    + "); loading it");
            return false;
        }
    }

    /** Called on the WebView's Looper, including after application callbacks. */
    private boolean canUseIntentFallback(long generation) {
        return !mDestroyed && mHost != null && mNavigationGeneration.get() == generation;
    }

    @Override
    public void onResourceRequest(long id, String url, String method, String headers,
            int context, boolean mainFrame) {
        if (mHost == null) return;
        // NavigationStarting and resource admission run on the same WebView STA.
        // Claim before dispatch: a delayed older worker must not consume the next
        // navigation's allowance or reread a later publication's body and MIME.
        PendingData observed = TRACE_NAVIGATION ? mPendingData.get() : null;
        boolean armed = observed != null && observed.answer.get();
        PendingData data = claimData(url, context, mainFrame);
        if (TRACE_NAVIGATION && context == CONTEXT_DOCUMENT) {
            traceNavigation("event=request request=" + id + " main=" + mainFrame
                    + " observed=" + (observed != null ? observed.number : 0)
                    + " armed-before=" + armed
                    + " matches=" + (observed != null
                            && observed.url.equals(ApiNavigations.document(url)))
                    + " claimed=" + (data != null ? data.number : 0));
        }
        sRequests.execute(() -> answerRequest(id, url, method, headers, context, mainFrame, data));
    }

    private PendingData claimData(String url, int context, boolean mainFrame) {
        PendingData data = mPendingData.get();
        return data != null && context == CONTEXT_DOCUMENT && mainFrame
                && data.url.equals(ApiNavigations.document(url))
                && data.answer.compareAndSet(true, false) ? data : null;
    }

    @Override
    public String onBridgeCall(String object, String method, String argsJson) {
        return JsBridge.call(mInterfaces, mRequireAnnotation, object, method, argsJson);
    }

    @Override
    public void onBridgeRequest(long id, String body) {
        mBridgeDispatcher.submit(mHost, id, body);
    }

    // ---- Requests (a worker thread) ----

    private static final int CONTEXT_DOCUMENT = 1;
    private static final int CONTEXT_IMAGE = 3;

    private void answerRequest(long id, String url, String method, String headers, int context,
            boolean mainFrame, PendingData data) {
        WebView2Host host = mHost;
        if (host == null) return;
        WebResourceResponse response = null;
        byte[] ownedBody = null;
        try {
            String appUrl = FileUrls.fromWebView2(url);
            if (data != null) {
                // The published document's own array, which nothing changes (JNI copies
                // it). App-supplied streams still take the read/close path below, even
                // ByteArrayInputStreams. A later publication replaces the whole snapshot.
                // Once claimed, other requests for the URL take the ordinary path below.
                ownedBody = data.body;
                response = new WebResourceResponse(data.mime, "UTF-8", null);
            }
            if (response == null && mInterceptsRequests) {
                response = mClient.shouldInterceptRequest(mView,
                        new Request(appUrl, mainFrame, false, false, method, parseHeaders(headers)));
            }
            if (response == null && FileUrls.isFile(url)) {
                response = FileUrls.load(mContext, appUrl,
                        mSettings.getAllowFileAccess() || appUrl.startsWith("file:///android_"));
            }
            if (response == null && !FileUrls.isFile(url) && blocked(url, context)) {
                response = new WebResourceResponse("text/plain", null, 403, "Blocked",
                        null, new java.io.ByteArrayInputStream(new byte[0]));
            }
        } catch (RuntimeException e) {
            Log.e(TAG, "answering " + url, e);
            response = null;
        }
        if (response == null) {
            if (TRACE_NAVIGATION && context == CONTEXT_DOCUMENT) {
                traceNavigation("event=response request=" + id + " status=0 owner="
                        + (data != null ? data.number : 0));
            }
            host.respond(id, 0, "", "", null);
            return;
        }
        int status = response.getStatusCode() > 0 ? response.getStatusCode() : 200;
        if (TRACE_NAVIGATION && context == CONTEXT_DOCUMENT) {
            traceNavigation("event=response request=" + id + " status=" + status
                    + " owner=" + (data != null ? data.number : 0)
                    + " inline=" + (ownedBody != null));
        }
        String reason = response.getReasonPhrase() != null ? response.getReasonPhrase() : "OK";
        StringBuilder h = new StringBuilder();
        String mime = response.getMimeType();
        if (mime != null) {
            h.append("Content-Type: ").append(mime);
            if (response.getEncoding() != null) h.append("; charset=").append(response.getEncoding());
            h.append("\r\n");
        }
        Map<String, String> extra = response.getResponseHeaders();
        if (extra != null) {
            for (Map.Entry<String, String> e : extra.entrySet()) {
                if (mime != null && "content-type".equalsIgnoreCase(e.getKey())) continue;
                h.append(e.getKey()).append(": ").append(e.getValue()).append("\r\n");
            }
        }
        host.respond(id, status, reason, h.toString(),
                ownedBody != null ? ownedBody : readAll(response.getData()));
    }

    private boolean blocked(String url, int context) {
        if (!url.startsWith("http:") && !url.startsWith("https:")) return false;
        if (mSettings.getBlockNetworkLoads()) return true;
        return context == CONTEXT_IMAGE
                && (mSettings.getBlockNetworkImage() || !mSettings.getLoadsImagesAutomatically());
    }

    private static byte[] readAll(InputStream in) {
        if (in == null) return new byte[0];
        try (InputStream s = in) {
            int maxArray = Integer.MAX_VALUE - 8;
            ArrayList<byte[]> chunks = null;
            int total = 0;
            byte[] chunk;
            int chunkPos = 0;
            int avail = 0;
            try {
                avail = s.available();
            } catch (Exception ignored) {
                // This is only an allocation hint. A readable app stream can
                // decline to implement it; continue with bounded chunks.
            }
            if (avail > 0 && avail <= 16 * 1024 * 1024) {
                byte[] first = new byte[avail];
                int pos = 0;
                while (pos < first.length) {
                    int n = s.read(first, pos, first.length - pos);
                    if (n <= 0) return pos == 0 ? new byte[0] : Arrays.copyOf(first, pos);
                    pos += n;
                }
                byte[] probe = new byte[1];
                int extra = s.read(probe, 0, 1);
                if (extra <= 0) return first;
                chunks = new ArrayList<>();
                chunks.add(first);
                chunk = new byte[16384];
                chunk[0] = probe[0];
                chunkPos = 1;
                total = pos + 1;
            } else {
                chunk = new byte[16384];
            }
            while (true) {
                if (chunkPos == chunk.length) {
                    if (chunks == null) chunks = new ArrayList<>();
                    chunks.add(chunk);
                    chunk = new byte[65536];
                    chunkPos = 0;
                }
                int n = s.read(chunk, chunkPos, chunk.length - chunkPos);
                if (n <= 0) break;
                if (total > maxArray - n) throw new OutOfMemoryError("Stream exceeds max array size");
                chunkPos += n;
                total += n;
            }
            if (chunks == null) {
                return chunkPos == 0 ? new byte[0]
                        : (chunkPos == chunk.length ? chunk : Arrays.copyOf(chunk, chunkPos));
            }
            byte[] out = new byte[total];
            int outPos = 0;
            for (int i = 0, size = chunks.size(); i < size; i++) {
                byte[] c = chunks.get(i);
                System.arraycopy(c, 0, out, outPos, c.length);
                outPos += c.length;
            }
            if (chunkPos > 0) System.arraycopy(chunk, 0, out, outPos, chunkPos);
            return out;
        } catch (Exception e) {
            return new byte[0];
        }
    }

    private static Map<String, String> parseHeaders(String headers) {
        Map<String, String> out = new LinkedHashMap<>();
        if (headers == null) return out;
        for (String line : headers.split("\r\n")) {
            int colon = line.indexOf(':');
            if (colon > 0) out.put(line.substring(0, colon).trim(), line.substring(colon + 1).trim());
        }
        return out;
    }

    // ---- Events (the WebView's Looper) ----

    private void setProgress(int progress) {
        if (progress == mProgress) return;
        mProgress = progress;
        WebChromeClient chrome = mChrome;
        if (chrome != null) chrome.onProgressChanged(mView, progress);
    }

    private void handleEvent(int type, long id, int arg, String a, String b, String c,
            byte[] bytes) {
        if (mDestroyed && type != WebView2Host.EVENT_SCRIPT_RESULT) return;
        WebChromeClient chrome = mChrome;
        switch (type) {
            case WebView2Host.EVENT_AUTH_EXTENSION:
                mAuthBridge.installed(arg, a);
                break;
            case WebView2Host.EVENT_AUTH_BRIDGE:
                mAuthBridge.event(id, arg, a, b, c);
                break;
            case WebView2Host.EVENT_READY:
                if (GesherWebView.DEBUG) GesherWebView.log("WebView2 " + a + " ready");
                break;
            case WebView2Host.EVENT_FAILED:
                GesherWebView.log("WebView2: " + a);
                break;
            case WebView2Host.EVENT_PAGE_STARTED: {
                String url = FileUrls.fromWebView2(a);
                mUrl = url;
                // The ports the page had are gone with it.
                retirePagePorts();
                mGeolocation.pageGone();
                for (MessageListener l : mMessageListeners.values()) l.replyProxies.clear();
                setProgress(10);
                mClient.onPageStarted(mView, url, null);
                break;
            }
            case WebView2Host.EVENT_PAGE_FINISHED: {
                String url = FileUrls.fromWebView2(a);
                if (url != null && !url.isEmpty()) mUrl = url;
                int http = (int) id;
                Request request = new Request(mUrl, true, false, false, "GET", null);
                if (http >= 400) {
                    mClient.onReceivedHttpError(mView, request, new WebResourceResponse(
                            "text/html", null, http, "HTTP " + http, null, null));
                } else if (arg >= 0 && arg != 14 /* OPERATION_CANCELED */
                        && !"network-errors".equals(c)) {
                    final int code = errorCode(arg);
                    final String description = "net::" + errorName(arg);
                    mClient.onReceivedError(mView, request, new WebResourceError() {
                        @Override
                        public int getErrorCode() {
                            return code;
                        }

                        @Override
                        public CharSequence getDescription() {
                            return description;
                        }
                    });
                }
                setProgress(100);
                // Each main-frame load's outcome, without its address: the scheme only.
                GesherWebView.log("page " + sPagesFinished.incrementAndGet() + " finished ("
                        + scheme(mUrl) + ", " + (http >= 400 ? "HTTP " + http
                        : arg == 14 ? "canceled" : arg >= 0 ? "net::" + errorName(arg) : "ok")
                        + ")");
                if (!sFirstPage) {
                    sFirstPage = true;
                    GesherWebView.log("first page loaded: " + mUrl);
                }
                mClient.onPageFinished(mView, mUrl);
                measureContent();
                refreshHistory();
                if (GesherWebView.DEBUG) capturePreviewForLog(mUrl);
                break;
            }
            case WebView2Host.EVENT_SOURCE_CHANGED: {
                String url = FileUrls.fromWebView2(a);
                if (url != null && !url.isEmpty() && !"about:blank".equals(url)) {
                    String previous = mUrl;
                    mUrl = url;
                    mClient.doUpdateVisitedHistory(mView, url, false);
                    // Android also finishes main-frame same-document fragment navigations.
                    // OAuth clients can use #close without a network NavigationCompleted.
                    if (arg == 0 && fragmentNavigation(previous, url)) {
                        mClient.onPageFinished(mView, url);
                    }
                }
                break;
            }
            case WebView2Host.EVENT_HISTORY:
                mCanGoBack = (arg & 1) != 0;
                mCanGoForward = (arg & 2) != 0;
                refreshHistory();
                break;
            case WebView2Host.EVENT_TITLE:
                mTitle = a;
                if (chrome != null) chrome.onReceivedTitle(mView, a);
                break;
            case WebView2Host.EVENT_CONTENT_LOADING:
                setProgress(Math.max(mProgress, 30));
                break;
            case WebView2Host.EVENT_DOM_CONTENT_LOADED:
                setProgress(Math.max(mProgress, 70));
                break;
            case WebView2Host.EVENT_SCRIPT_RESULT: {
                ValueCallback<String> cb = mScriptCallbacks.remove(id);
                if (cb != null) cb.onReceiveValue(arg >= 0 ? a : null);
                break;
            }
            case WebView2Host.EVENT_DIALOG:
                showDialog(id, arg, a, b, c);
                break;
            case WebView2Host.EVENT_CONSOLE:
                console(a, b);
                break;
            case WebView2Host.EVENT_DOWNLOAD: {
                DownloadListener listener = mDownloadListener;
                if (listener != null) {
                    listener.onDownloadStart(a, mSettings.getUserAgentString(), c, b, id);
                }
                break;
            }
            case WebView2Host.EVENT_FOCUS:
                if (arg == 1) {
                    if (!mView.hasFocus()) mView.requestFocus();
                } else if (arg == 2 || arg == 3) {
                    View next = mView.focusSearch(arg == 2 ? View.FOCUS_FORWARD : View.FOCUS_BACKWARD);
                    if (next != null) next.requestFocus();
                }
                break;
            case WebView2Host.EVENT_PROCESS_FAILED: {
                boolean handled = mClient.onRenderProcessGone(mView, new RenderProcessGoneDetail() {
                    @Override
                    public boolean didCrash() {
                        return true;
                    }

                    @Override
                    public int rendererPriorityAtExit() {
                        return WebView.RENDERER_PRIORITY_IMPORTANT;
                    }
                });
                GesherWebView.log("WebView2's process failed (kind " + arg + ")"
                        + (handled ? "" : "; the app did not handle it"));
                break;
            }
            case WebView2Host.EVENT_NEW_WINDOW:
                newWindow(id, arg != 0, a, "dialog".equals(b));
                break;
            case WebView2Host.EVENT_CLOSE_WINDOW:
                if (chrome != null) chrome.onCloseWindow(mView);
                break;
            case WebView2Host.EVENT_WEB_MESSAGE:
                webMessage(a, b);
                break;
            case WebView2Host.EVENT_DEVTOOLS_RESULT: {
                ValueCallback<String> cb = mDevToolsCallbacks.remove(id);
                if (cb != null) cb.onReceiveValue(arg >= 0 ? a : null);
                break;
            }
            case WebView2Host.EVENT_DEVTOOLS_EVENT:
                if ("Page.fileChooserOpened".equals(a)) fileChooserOpened(b);
                break;
            case WebView2Host.EVENT_PERMISSION:
                permission(id, arg, a);
                break;
            case WebView2Host.EVENT_BASIC_AUTH:
                basicAuth(id, a, b);
                break;
            case WebView2Host.EVENT_CLIENT_CERT:
                clientCert(id, arg, a, b, c);
                break;
            case WebView2Host.EVENT_SERVER_CERT_ERROR:
                serverCertError(id, arg, a, b);
                break;
            case WebView2Host.EVENT_FIND: {
                if ("unsupported".equals(a)) {
                    // An older runtime: the script finds.
                    mNativeFind = false;
                    if (mFindTerm != null) scriptFind("start", mFindTerm);
                    break;
                }
                WebView.FindListener listener = mFindListener;
                // WebView2's active match index is 1-based; Android's ordinal 0-based.
                if (listener != null && mFindTerm != null) {
                    listener.onFindResultReceived(Math.max(0, (int) id - 1), arg,
                            !"count".equals(a) || id > 0);
                }
                break;
            }
            case WebView2Host.EVENT_FILE_DIALOG: {
                ValueCallback<String[]> cb = mFileDialogs.remove(id);
                if (cb != null) cb.onReceiveValue(arg < 0 || a == null || a.isEmpty() ? null : a.split("\n"));
                break;
            }
            case WebView2Host.EVENT_CAPTURE: {
                ValueCallback<String> cb = mScriptCallbacks.remove(id);
                if (cb != null) cb.onReceiveValue(bytes != null ? Base64.encodeToString(bytes,
                        Base64.NO_WRAP) : null);
                break;
            }
            default:
                break;
        }
    }

    private static boolean fragmentNavigation(String previous, String current) {
        if (previous == null || previous.equals(current)) return false;
        int oldFragment = previous.indexOf('#'), newFragment = current.indexOf('#');
        String oldBase = oldFragment < 0 ? previous : previous.substring(0, oldFragment);
        String newBase = newFragment < 0 ? current : current.substring(0, newFragment);
        return oldBase.equals(newBase);
    }

    // ---- Windows, messages, files, permissions, authentication (the WebView's Looper) ----

    /**
     * window.open: WebChromeClient.onCreateWindow when the settings support multiple
     * windows (the page gets the WebView the app puts in the WebViewTransport, which must
     * not have loaded anything yet); else the page opens in this WebView, as Android's.
     */
    private void newWindow(long id, boolean user, String url, boolean dialog) {
        final WebView2Host host = mHost;
        if (host == null) return;
        WebChromeClient chrome = mChrome;
        String appUrl = url != null ? FileUrls.fromWebView2(url) : "";
        if (!mSettings.supportMultipleWindows() || chrome == null) {
            host.completeNewWindow(id, null);
            if (!appUrl.isEmpty() && !"about:blank".equals(appUrl)) loadUrl(appUrl);
            return;
        }
        if (!user && !mSettings.getJavaScriptCanOpenWindowsAutomatically()) {
            host.completeNewWindow(id, null);
            return;
        }
        final WebView.WebViewTransport transport = mView.new WebViewTransport();
        final AtomicBoolean done = new AtomicBoolean();
        Handler handler = new Handler(mUi.getLooper()) {
            @Override
            public void handleMessage(Message m) {
                if (!done.compareAndSet(false, true)) return;
                WebView w = transport.getWebView();
                WebView2Host window = null;
                if (w != null && w != mView
                        && w.getWebViewProvider() instanceof GesherWebViewProvider) {
                    window = ((GesherWebViewProvider) w.getWebViewProvider()).mHost;
                }
                if (w != null && window == null) {
                    GesherWebView.log("onCreateWindow: the WebView has no WebView2 of its own");
                }
                host.completeNewWindow(id, window);
            }
        };
        Message msg = handler.obtainMessage();
        msg.obj = transport;
        boolean created = false;
        try {
            created = chrome.onCreateWindow(mView, dialog, user, msg);
        } catch (RuntimeException e) {
            Log.e(TAG, "onCreateWindow", e);
        }
        if (!created && done.compareAndSet(false, true)) host.completeNewWindow(id, null);
    }

    /** chrome.webview.postMessage from the page: a page port's message (PageScripts.PORTS). */
    private void webMessage(String json, String source) {
        try {
            Object v = new org.json.JSONTokener(json).nextValue();
            if (!(v instanceof JSONObject)) return;
            JSONObject m = (JSONObject) v;
            if (m.has("gesherGeo")) {
                mGeolocation.onMessage(m, source);
                return;
            }
            String listener = m.optString("gesherListener", null);
            if (listener != null) {
                MessageListener l = mMessageListeners.get(listener);
                if (l != null) SupportLib.deliver(this, l, WebMessagePayload.read(m), source);
                return;
            }
            receivePagePortMessage(m);
        } catch (Exception e) {
            // not a port's message
        }
    }

    /**
     * {@code <input type=file>} opened (the DevTools protocol's file chooser interception):
     * WebChromeClient.onShowFileChooser, or, when the app does not handle it, a Windows file
     * dialog. The files reach the input with DOM.setFileInputFiles.
     */
    private void fileChooserOpened(String json) {
        final int node;
        final boolean multiple;
        try {
            JSONObject p = new JSONObject(json);
            node = p.getInt("backendNodeId");
            multiple = "selectMultiple".equals(p.optString("mode"));
        } catch (Exception e) {
            return;
        }
        devTools("DOM.resolveNode", "{\"backendNodeId\":" + node + "}", resolved -> {
            String objectId = null;
            try {
                objectId = new JSONObject(resolved).getJSONObject("object").getString("objectId");
            } catch (Exception e) {
                objectId = null;
            }
            if (objectId == null) {
                showFileChooser(node, null, multiple, "", false);
                return;
            }
            final String oid = objectId;
            devTools("Runtime.callFunctionOn", "{\"objectId\":" + JSONObject.quote(oid)
                    + ",\"returnByValue\":true,\"functionDeclaration\":" + JSONObject.quote(
                            "function() { return {accept: this.accept || '',"
                                    + " capture: this.hasAttribute('capture')}; }") + "}", r -> {
                String accept = "";
                boolean capture = false;
                try {
                    JSONObject v = new JSONObject(r).getJSONObject("result").getJSONObject("value");
                    accept = v.optString("accept");
                    capture = v.optBoolean("capture");
                } catch (Exception e) {
                    // the defaults
                }
                showFileChooser(node, oid, multiple, accept, capture);
            });
        });
    }

    private void showFileChooser(int node, String objectId, boolean multiple, String accept,
            boolean capture) {
        final String[] types = accept == null || accept.trim().isEmpty() ? new String[0]
                : accept.trim().split("\\s*,\\s*");
        final AtomicBoolean answered = new AtomicBoolean();
        ValueCallback<Uri[]> callback = uris -> {
            if (!answered.compareAndSet(false, true)) {
                throw new IllegalStateException("Duplicate showFileChooser result");
            }
            mUi.post(() -> chooseFiles(node, objectId, uris != null ? paths(uris) : null));
        };
        WebChromeClient.FileChooserParams params = new WebChromeClient.FileChooserParams() {
            @Override
            public int getMode() {
                return multiple ? MODE_OPEN_MULTIPLE : MODE_OPEN;
            }

            @Override
            public String[] getAcceptTypes() {
                return types.length > 0 ? types.clone() : new String[] {""};
            }

            @Override
            public boolean isCaptureEnabled() {
                return capture;
            }

            @Override
            public CharSequence getTitle() {
                return null;
            }

            @Override
            public String getFilenameHint() {
                return null;
            }

            @Override
            public Intent createIntent() {
                Intent i = new Intent(Intent.ACTION_GET_CONTENT);
                i.addCategory(Intent.CATEGORY_OPENABLE);
                String mime = types.length == 1 && types[0].contains("/") ? types[0] : "*/*";
                i.setType(mime);
                if (multiple) i.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
                return i;
            }
        };
        WebChromeClient chrome = mChrome;
        boolean handled = false;
        if (chrome != null) {
            try {
                handled = chrome.onShowFileChooser(mView, callback, params);
            } catch (RuntimeException e) {
                Log.e(TAG, "onShowFileChooser", e);
            }
        }
        if (handled || mHost == null) return;
        answered.set(true);
        // Not handled by the app: Gesher's default, a Windows file dialog.
        long id = mNextCallback.getAndIncrement();
        mFileDialogs.put(id, paths -> chooseFiles(node, objectId, paths));
        mHost.showFileDialog(id, multiple, null, fileFilters(types));
        GesherWebView.log("file chooser: a Windows file dialog");
    }

    /** The chosen files (Windows paths) go to the input; none: the chooser is cancelled. */
    private void chooseFiles(int node, String objectId, String[] paths) {
        if (paths == null || paths.length == 0) {
            if (objectId != null) {
                devTools("Runtime.callFunctionOn", "{\"objectId\":" + JSONObject.quote(objectId)
                        + ",\"functionDeclaration\":" + JSONObject.quote("function() {"
                        + " this.dispatchEvent(new Event('cancel', {bubbles: true})); }") + "}",
                        null);
            }
            return;
        }
        JSONArray files = new JSONArray();
        for (String p : paths) files.put(p);
        devTools("DOM.setFileInputFiles", "{\"files\":" + files + ",\"backendNodeId\":" + node
                + "}", r -> {
            if (r == null) GesherWebView.log("file chooser: DOM.setFileInputFiles failed");
        });
    }

    /** The app's Uris as Windows paths: file: as they are, content: copied to the cache. */
    private String[] paths(Uri[] uris) {
        List<String> out = new ArrayList<>();
        for (Uri u : uris) {
            if (u == null) continue;
            try {
                if ("file".equals(u.getScheme()) && u.getPath() != null) {
                    out.add(WebView2Host.windowsPath(u.getPath()));
                } else if ("content".equals(u.getScheme())) {
                    String name = u.getLastPathSegment();
                    if (name == null || name.isEmpty()) name = "upload";
                    name = name.replaceAll("[\\\\/:*?\"<>|]", "_");
                    File dir = new File(mContext.getCacheDir(), "webview-uploads");
                    dir.mkdirs();
                    File f = new File(dir, name);
                    try (InputStream in = mContext.getContentResolver().openInputStream(u);
                         OutputStream o = new FileOutputStream(f)) {
                        byte[] buf = new byte[16384];
                        int n;
                        while (in != null && (n = in.read(buf)) > 0) o.write(buf, 0, n);
                    }
                    out.add(WebView2Host.windowsPath(f.getAbsolutePath()));
                } else {
                    GesherWebView.log("file chooser: cannot upload " + u);
                }
            } catch (Exception e) {
                GesherWebView.log("file chooser: " + u + ": " + e);
            }
        }
        return out.toArray(new String[0]);
    }

    /** IFileDialog filters ("Name|*.a;*.b" lines) for an input's accept types. */
    private static String fileFilters(String[] types) {
        StringBuilder patterns = new StringBuilder();
        for (String t : types) {
            String type = t.trim().toLowerCase(java.util.Locale.ROOT);
            String p;
            if (type.startsWith(".")) {
                p = "*" + type;
            } else if (type.equals("image/*")) {
                p = "*.png;*.jpg;*.jpeg;*.gif;*.bmp;*.webp;*.svg;*.ico";
            } else if (type.equals("video/*")) {
                p = "*.mp4;*.webm;*.mkv;*.avi;*.mov;*.wmv";
            } else if (type.equals("audio/*")) {
                p = "*.mp3;*.wav;*.ogg;*.oga;*.m4a;*.flac;*.aac;*.wma";
            } else {
                String ext = android.webkit.MimeTypeMap.getSingleton().getExtensionFromMimeType(type);
                p = ext != null ? "*." + ext : null;
            }
            if (p == null) continue;
            if (patterns.length() > 0) patterns.append(';');
            patterns.append(p);
        }
        String all = text("files_all") + "|*.*";
        return patterns.length() > 0 ? text("files_accepted") + "|" + patterns + "\n" + all : all;
    }

    /** COREWEBVIEW2_PERMISSION_KIND. */
    private static final int PERMISSION_MICROPHONE = 1;
    private static final int PERMISSION_CAMERA = 2;
    private static final int PERMISSION_GEOLOCATION = 3;
    private static final int PERMISSION_AUTOPLAY = 9;
    private static final int PERMISSION_MIDI_SYSEX = 11;

    /** The origin ("scheme://host[:port]/") the app sees for a page URL. */
    private static String appOrigin(String webView2Url) {
        Uri u = Uri.parse(FileUrls.fromWebView2(webView2Url != null ? webView2Url : ""));
        if ("file".equals(u.getScheme())) return "file:///";
        String origin = u.getScheme() + "://" + u.getHost() + (u.getPort() > 0 ? ":" + u.getPort() : "");
        return origin + "/";
    }

    /**
     * A page asks for a permission: geolocation through
     * WebChromeClient.onGeolocationPermissionsShowPrompt, camera, microphone and MIDI SysEx
     * through onPermissionRequest, autoplay by WebSettings; the rest is denied, as Android's
     * WebView has none of them.
     */
    private void permission(long id, int kind, String url) {
        final WebView2Host host = mHost;
        if (host == null) return;
        WebChromeClient chrome = mChrome;
        String origin = appOrigin(url);
        switch (kind) {
            case PERMISSION_GEOLOCATION: {
                GesherGeolocationPermissions store = (GesherGeolocationPermissions)
                        GeolocationPermissions.getInstance();
                Boolean retained = store.retained(origin);
                if (!mSettings.geolocationEnabled() || chrome == null || retained != null) {
                    host.completePermission(id, Boolean.TRUE.equals(retained)
                            && mSettings.geolocationEnabled() ? WebView2Host.PERMISSION_ALLOW
                            : WebView2Host.PERMISSION_DENY, false);
                    break;
                }
                AtomicBoolean done = new AtomicBoolean();
                chrome.onGeolocationPermissionsShowPrompt(origin, (o, allow, retain) -> {
                    if (!done.compareAndSet(false, true)) return;
                    if (retain) store.retain(origin, allow);
                    host.completePermission(id, allow ? WebView2Host.PERMISSION_ALLOW
                            : WebView2Host.PERMISSION_DENY, retain);
                });
                break;
            }
            case PERMISSION_CAMERA:
            case PERMISSION_MICROPHONE:
            case PERMISSION_MIDI_SYSEX: {
                String resource = kind == PERMISSION_CAMERA ? PermissionRequest.RESOURCE_VIDEO_CAPTURE
                        : kind == PERMISSION_MICROPHONE ? PermissionRequest.RESOURCE_AUDIO_CAPTURE
                        : PermissionRequest.RESOURCE_MIDI_SYSEX;
                Uri originUri = Uri.parse(origin);
                AtomicBoolean done = new AtomicBoolean();
                PermissionRequest request = new PermissionRequest() {
                    @Override
                    public Uri getOrigin() {
                        return originUri;
                    }

                    @Override
                    public String[] getResources() {
                        return new String[] {resource};
                    }

                    @Override
                    public void grant(String[] resources) {
                        if (!done.compareAndSet(false, true)) return;
                        boolean ok = resources != null && Arrays.asList(resources).contains(resource);
                        host.completePermission(id, ok ? WebView2Host.PERMISSION_ALLOW
                                : WebView2Host.PERMISSION_DENY, false);
                    }

                    @Override
                    public void deny() {
                        if (!done.compareAndSet(false, true)) return;
                        host.completePermission(id, WebView2Host.PERMISSION_DENY, false);
                    }
                };
                if (chrome != null) {
                    chrome.onPermissionRequest(request);  // its default denies
                } else {
                    request.deny();
                }
                break;
            }
            case PERMISSION_AUTOPLAY:
                host.completePermission(id, mSettings.getMediaPlaybackRequiresUserGesture()
                        ? WebView2Host.PERMISSION_DENY : WebView2Host.PERMISSION_ALLOW, false);
                break;
            default:
                host.completePermission(id, WebView2Host.PERMISSION_DENY, false);
                break;
        }
    }

    /** HTTP Basic authentication: WebViewClient.onReceivedHttpAuthRequest (its default cancels). */
    private void basicAuth(long id, String url, String challenge) {
        final WebView2Host host = mHost;
        if (host == null) return;
        String hostName = Uri.parse(url != null ? url : "").getHost();
        String realm = "";
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("realm=\"([^\"]*)\"",
                java.util.regex.Pattern.CASE_INSENSITIVE).matcher(challenge != null ? challenge : "");
        if (m.find()) realm = m.group(1);
        promptHttpAuth(url, hostName, realm, (proceed, user, password) ->
                host.completeBasicAuth(id, proceed, user, password));
    }

    private void promptHttpAuth(String url, String hostName, String realm, WebViewAuthBridge.Reply reply) {
        if (hostName == null || hostName.isEmpty()) hostName = Uri.parse(url).getHost();
        final String[] saved = getHttpAuthUsernamePassword(hostName, realm);
        final AtomicBoolean done = new AtomicBoolean();
        HttpAuthHandler handler = new HttpAuthHandler() {
            @Override
            public boolean useHttpAuthUsernamePassword() {
                return saved != null;
            }

            @Override
            public void cancel() {
                if (done.compareAndSet(false, true)) reply.answer(false, "", "");
            }

            @Override
            public void proceed(String username, String password) {
                if (done.compareAndSet(false, true)) {
                    reply.answer(true, username != null ? username : "",
                            password != null ? password : "");
                }
            }
        };
        mClient.onReceivedHttpAuthRequest(mView, handler, hostName, realm);
    }

    /**
     * A server asks for a client certificate: WebViewClient.onReceivedClientCertRequest (its
     * default cancels). WebView2 takes certificates from Windows' store only, so proceed()
     * selects the store's certificate equal to the chain's first. As in Android's WebView,
     * ignore() and cancel() both go on without a certificate (the server decides whether it
     * needs one); cancel() also answers later requests from the same host:port that way.
     */
    private void clientCert(long id, int port, String hostName, String certsJson, String casJson) {
        final WebView2Host host = mHost;
        if (host == null) return;
        final String hostPort = hostName + ":" + port;
        if (sDeniedClientCerts.contains(hostPort)) {
            host.completeClientCert(id, -1);
            return;
        }
        final List<byte[]> ders = new ArrayList<>();
        try {
            JSONArray certs = new JSONArray(certsJson);
            for (int i = 0; i < certs.length(); i++) ders.add(pemToDer(certs.getJSONObject(i).optString("pem")));
        } catch (Exception e) {
            // none
        }
        final List<Principal> principals = new ArrayList<>();
        try {
            JSONArray cas = new JSONArray(casJson);
            for (int i = 0; i < cas.length(); i++) {
                try {
                    principals.add(new javax.security.auth.x500.X500Principal(cas.getString(i)));
                } catch (IllegalArgumentException e) {
                    // not a distinguished name
                }
            }
        } catch (Exception e) {
            // none
        }
        final AtomicBoolean done = new AtomicBoolean();
        ClientCertRequest request = new ClientCertRequest() {
            @Override
            public String[] getKeyTypes() {
                return new String[] {"RSA", "ECDSA"};
            }

            @Override
            public Principal[] getPrincipals() {
                return principals.isEmpty() ? null : principals.toArray(new Principal[0]);
            }

            @Override
            public String getHost() {
                return hostName;
            }

            @Override
            public int getPort() {
                return port;
            }

            @Override
            public void proceed(PrivateKey privateKey, X509Certificate[] chain) {
                if (!done.compareAndSet(false, true)) return;
                int choice = -1;
                try {
                    byte[] want = chain != null && chain.length > 0 ? chain[0].getEncoded() : null;
                    for (int i = 0; want != null && i < ders.size(); i++) {
                        if (Arrays.equals(want, ders.get(i))) choice = i;
                    }
                } catch (Exception e) {
                    choice = -1;
                }
                if (choice < 0) {
                    GesherWebView.log("client certificate: not in Windows' certificate store;"
                            + " going on without one");
                }
                host.completeClientCert(id, choice);
            }

            @Override
            public void ignore() {
                if (done.compareAndSet(false, true)) host.completeClientCert(id, -1);
            }

            @Override
            public void cancel() {
                if (!done.compareAndSet(false, true)) return;
                sDeniedClientCerts.add(hostPort);
                host.completeClientCert(id, -1);
            }
        };
        mClient.onReceivedClientCertRequest(mView, request);
    }

    private static byte[] pemToDer(String pem) {
        String body = pem.replaceAll("-----[^-]+-----", "").replaceAll("\\s", "");
        return Base64.decode(body, Base64.DEFAULT);
    }

    /** A certificate error: WebViewClient.onReceivedSslError (its default cancels). */
    private void serverCertError(long id, int status, String url, String pem) {
        final WebView2Host host = mHost;
        if (host == null) return;
        int primary;
        switch (status) {
            case 1: primary = SslError.SSL_IDMISMATCH; break;  // COMMON_NAME_IS_INCORRECT
            case 2: primary = SslError.SSL_EXPIRED; break;     // EXPIRED
            case 4:                                            // REVOKED
            case 3: primary = SslError.SSL_INVALID; break;     // CLIENT_CERTIFICATE_CONTAINS_ERRORS
            default: primary = SslError.SSL_UNTRUSTED; break;  // IS_INVALID and the rest
        }
        SslCertificate certificate = null;
        try {
            X509Certificate x509 = (X509Certificate) CertificateFactory.getInstance("X.509")
                    .generateCertificate(new ByteArrayInputStream(pemToDer(pem)));
            certificate = new SslCertificate(x509);
        } catch (Exception | LinkageError e) {
            GesherWebView.log("certificate error: the certificate does not parse (" + e + ")");
        }
        String appUrl = FileUrls.fromWebView2(url);
        SslError error = certificate != null ? new SslError(primary, certificate, appUrl)
                : new SslError(primary, new SslCertificate("", "", "", ""), appUrl);
        final AtomicBoolean done = new AtomicBoolean();
        SslErrorHandler handler = new SslErrorHandler() {
            @Override
            public void proceed() {
                if (done.compareAndSet(false, true)) host.completeServerCertError(id, true);
            }

            @Override
            public void cancel() {
                if (done.compareAndSet(false, true)) host.completeServerCertError(id, false);
            }
        };
        mClient.onReceivedSslError(mView, handler, error);
    }

    /** The page's height in CSS pixels, for WRAP_CONTENT heights (getContentHeight). */
    private void measureContent() {
        evaluateJavaScript("Math.max(document.documentElement ? document.documentElement.scrollHeight"
                + " : 0, document.body ? document.body.scrollHeight : 0)", value -> {
            try {
                int h = (int) Double.parseDouble(value);
                if (h != mContentHeight) {
                    mContentHeight = h;
                    mView.requestLayout();
                }
            } catch (RuntimeException e) {
                // not a number
            }
        });
    }

    /** $GESHER_WEBVIEW_DEBUG: a picture of the page (CapturePreview), summarized. */
    private void capturePreviewForLog(String url) {
        mUi.postDelayed(() -> {
            if (mHost == null) return;
            long cb = mNextCallback.getAndIncrement();
            mScriptCallbacks.put(cb, base64 -> {
                if (base64 == null) {
                    GesherWebView.log("preview of " + url + ": none");
                    return;
                }
                byte[] png = Base64.decode(base64, Base64.DEFAULT);
                Bitmap bmp = BitmapFactory.decodeByteArray(png, 0, png.length);
                if (bmp == null) {
                    GesherWebView.log("preview of " + url + ": " + png.length + " bytes, undecodable");
                    return;
                }
                int center = bmp.getPixel(bmp.getWidth() / 2, bmp.getHeight() / 2) & 0xffffff;
                Map<Integer, Integer> counts = new HashMap<>();
                int light = 0;
                for (int y = 0; y < bmp.getHeight(); y += 4) {
                    for (int x = 0; x < bmp.getWidth(); x += 4) {
                        int p = bmp.getPixel(x, y) & 0xffffff;
                        counts.merge(p, 1, Integer::sum);
                        if (((p >> 16) & 0xff) > 200 && ((p >> 8) & 0xff) > 200 && (p & 0xff) > 200) {
                            light++;
                        }
                    }
                }
                int most = 0;
                int mostColor = 0;
                for (Map.Entry<Integer, Integer> e : counts.entrySet()) {
                    if (e.getValue() > most) {
                        most = e.getValue();
                        mostColor = e.getKey();
                    }
                }
                GesherWebView.log(String.format("preview of %s: %dx%d, center #%06x, most #%06x"
                        + " (%d of %d samples), %d light", url, bmp.getWidth(), bmp.getHeight(),
                        center, mostColor, most, ((bmp.getWidth() + 3) / 4)
                                * ((bmp.getHeight() + 3) / 4), light));
            });
            mHost.capturePreview(cb);
        }, 500);
    }

    private void console(String event, String json) {
        String message;
        String source = "";
        int line = 0;
        ConsoleMessage.MessageLevel level = ConsoleMessage.MessageLevel.LOG;
        try {
            JSONObject p = new JSONObject(json);
            if ("Runtime.exceptionThrown".equals(event)) {
                JSONObject details = p.getJSONObject("exceptionDetails");
                JSONObject exception = details.optJSONObject("exception");
                message = "Uncaught " + (exception != null
                        ? exception.optString("description", details.optString("text"))
                        : details.optString("text"));
                source = details.optString("url");
                line = details.optInt("lineNumber") + 1;
                level = ConsoleMessage.MessageLevel.ERROR;
            } else {
                StringBuilder text = new StringBuilder();
                JSONArray args = p.optJSONArray("args");
                for (int i = 0; args != null && i < args.length(); i++) {
                    JSONObject arg = args.getJSONObject(i);
                    if (text.length() > 0) text.append(' ');
                    if (arg.has("value")) {
                        text.append(String.valueOf(arg.get("value")));
                    } else {
                        text.append(arg.optString("description", arg.optString("type")));
                    }
                }
                message = text.toString();
                switch (p.optString("type")) {
                    case "error":
                    case "assert":
                        level = ConsoleMessage.MessageLevel.ERROR;
                        break;
                    case "warning":
                        level = ConsoleMessage.MessageLevel.WARNING;
                        break;
                    case "debug":
                        level = ConsoleMessage.MessageLevel.DEBUG;
                        break;
                    default:
                        level = ConsoleMessage.MessageLevel.LOG;
                }
                JSONObject stack = p.optJSONObject("stackTrace");
                JSONArray frames = stack != null ? stack.optJSONArray("callFrames") : null;
                if (frames != null && frames.length() > 0) {
                    JSONObject f = frames.getJSONObject(0);
                    source = f.optString("url");
                    line = f.optInt("lineNumber") + 1;
                }
            }
        } catch (Exception e) {
            message = json;
        }
        source = FileUrls.fromWebView2(source);
        ConsoleMessage cm = new ConsoleMessage(message, source, line, level);
        WebChromeClient chrome = mChrome;
        if (chrome == null || !chrome.onConsoleMessage(cm)) {
            Log.i("chromium", "[INFO:CONSOLE(" + line + ")] \"" + message + "\", source: "
                    + source + " (" + line + ")");
        }
    }

    private void showDialog(long id, int kind, String url, String message, String defaultText) {
        final WebView2Host host = mHost;
        JsPromptResult result = new JsPromptResult(r -> {
            if (host == null) return;
            String text = r instanceof JsPromptResult ? ((JsPromptResult) r).getStringResult()
                    : null;
            host.completeDialog(id, r.getResult(), text != null ? text : "");
        });
        JsDialogHelper helper = new JsDialogHelper(result, kind, defaultText, message,
                FileUrls.fromWebView2(url));
        WebChromeClient chrome = mChrome;
        if (chrome == null || !helper.invokeCallback(chrome, mView)) {
            helper.showDialog(mContext);
        }
    }

    private static int errorCode(int status) {
        switch (status) {
            case 1: // CERTIFICATE_COMMON_NAME_IS_INCORRECT
            case 2: // CERTIFICATE_EXPIRED
            case 3: // CLIENT_CERTIFICATE_CONTAINS_ERRORS
            case 4: // CERTIFICATE_REVOKED
            case 5: // CERTIFICATE_IS_INVALID
                return WebViewClient.ERROR_FAILED_SSL_HANDSHAKE;
            case 6: // SERVER_UNREACHABLE
            case 9: // CONNECTION_ABORTED
            case 10: // CONNECTION_RESET
            case 11: // DISCONNECTED
            case 12: // CANNOT_CONNECT
                return WebViewClient.ERROR_CONNECT;
            case 7: // TIMEOUT
                return WebViewClient.ERROR_TIMEOUT;
            case 8: // ERROR_HTTP_INVALID_SERVER_RESPONSE
                return WebViewClient.ERROR_IO;
            case 13: // HOST_NAME_NOT_RESOLVED
                return WebViewClient.ERROR_HOST_LOOKUP;
            case 15: // REDIRECT_FAILED
                return WebViewClient.ERROR_REDIRECT_LOOP;
            case 17: // VALID_AUTHENTICATION_CREDENTIALS_REQUIRED
                return WebViewClient.ERROR_AUTHENTICATION;
            case 18: // VALID_PROXY_AUTHENTICATION_REQUIRED
                return WebViewClient.ERROR_PROXY_AUTHENTICATION;
            default:
                return WebViewClient.ERROR_UNKNOWN;
        }
    }

    private static long number(String decimal) {
        try {
            return decimal != null && !decimal.isEmpty() ? Long.parseLong(decimal) : 0;
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    private static String scheme(String url) {
        int colon = url != null ? url.indexOf(':') : -1;
        return colon > 0 ? url.substring(0, colon) : "none";
    }

    private static String errorName(int status) {
        String[] names = {"UNKNOWN", "CERT_COMMON_NAME_INVALID", "CERT_DATE_INVALID",
                "BAD_SSL_CLIENT_AUTH_CERT", "CERT_REVOKED", "CERT_INVALID", "ADDRESS_UNREACHABLE",
                "TIMED_OUT", "INVALID_HTTP_RESPONSE", "CONNECTION_ABORTED", "CONNECTION_RESET",
                "INTERNET_DISCONNECTED", "CONNECTION_FAILED", "NAME_NOT_RESOLVED", "ABORTED",
                "TOO_MANY_REDIRECTS", "UNEXPECTED", "AUTH_REQUIRED", "PROXY_AUTH_REQUIRED"};
        return status >= 0 && status < names.length ? "ERR_" + names[status] : "ERR_FAILED";
    }

    /** A WebResourceRequest for the app's callbacks. */
    private static final class Request implements WebResourceRequest {
        private final Uri mUrl;
        private final boolean mMainFrame;
        private final boolean mRedirect;
        private final boolean mGesture;
        private final String mMethod;
        private final Map<String, String> mHeaders;

        Request(String url, boolean mainFrame, boolean redirect, boolean gesture, String method,
                Map<String, String> headers) {
            mUrl = Uri.parse(url != null ? url : "");
            mMainFrame = mainFrame;
            mRedirect = redirect;
            mGesture = gesture;
            mMethod = method != null && !method.isEmpty() ? method : "GET";
            mHeaders = headers != null ? headers : Collections.emptyMap();
        }

        @Override
        public Uri getUrl() {
            return mUrl;
        }

        @Override
        public boolean isForMainFrame() {
            return mMainFrame;
        }

        @Override
        public boolean isRedirect() {
            return mRedirect;
        }

        @Override
        public boolean hasGesture() {
            return mGesture;
        }

        @Override
        public String getMethod() {
            return mMethod;
        }

        @Override
        public Map<String, String> getRequestHeaders() {
            return mHeaders;
        }
    }
}
