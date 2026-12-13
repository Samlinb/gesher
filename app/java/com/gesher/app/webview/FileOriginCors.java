package com.gesher.app.webview;

import java.util.ArrayList;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

/**
 * {@code WebSettings.setAllowUniversalAccessFromFileURLs(true)} on WebView2 (docs/webview.md,
 * "URLs"). Android exempts a file: page's requests from CORS; Gesher's file pages have the
 * https origin {@link FileUrls#ORIGIN}, so Chromium enforces CORS on them. With the setting on,
 * the DevTools protocol's Fetch domain pauses preflights (request stage) and XHR/fetch responses
 * (response stage): a preflight from the file origin is answered here, as if allowed, and its
 * cross-origin responses get CORS headers allowing it, credentials included. Requests of every
 * other origin, and the file origin's own resources, continue unchanged.
 *
 * <p>No Android dependency: the provider parses the protocol's JSON and builds its replies.
 */
final class FileOriginCors {
    private FileOriginCors() {}

    /**
     * Fetch.enable's parameters: the pauses this policy answers. Fetch filters reject the
     * resource type "Preflight"; WebView2 reports a preflight (and fetch()) as XHR (the WebView2
     * probe, step 5), so preflights are caught among XHR and fetch requests at the request stage
     * (the rest of them continue at once).
     */
    static final String ENABLE_PARAMS = "{\"patterns\":["
            + "{\"urlPattern\":\"*\",\"resourceType\":\"XHR\",\"requestStage\":\"Request\"},"
            + "{\"urlPattern\":\"*\",\"resourceType\":\"Fetch\",\"requestStage\":\"Request\"},"
            + "{\"urlPattern\":\"*\",\"resourceType\":\"XHR\",\"requestStage\":\"Response\"},"
            + "{\"urlPattern\":\"*\",\"resourceType\":\"Fetch\",\"requestStage\":\"Response\"}]}";

    /** The methods a preflight is allowed when it names none (it always should). */
    static final String DEFAULT_METHODS = "GET, HEAD, POST, PUT, DELETE, PATCH, OPTIONS";

    /**
     * Whether a request of {@code origin} (its Origin header, or null) to {@code url} is one of
     * the file origin's cross-origin requests.
     */
    static boolean applies(String fileOrigin, String origin, String url) {
        return fileOrigin != null && fileOrigin.equals(origin) && url != null
                && !url.equals(fileOrigin) && !url.startsWith(fileOrigin + "/");
    }

    /** How long a preflight answer may be reused, in seconds. */
    static final String PREFLIGHT_MAX_AGE = "600";

    /**
     * Whether a paused request is a CORS preflight: OPTIONS with Access-Control-Request-Method,
     * a header a page cannot set (a forbidden request header). A page's own OPTIONS request
     * reaches the server.
     */
    static boolean isPreflight(String method, List<String[]> requestHeaders) {
        return "OPTIONS".equals(method)
                && header(requestHeaders, "Access-Control-Request-Method") != null;
    }

    /** A header's value in name/value pairs, the name case-insensitive; null when absent. */
    static String header(List<String[]> headers, String name) {
        if (headers == null) return null;
        for (String[] h : headers) {
            if (h != null && h.length == 2 && h[0] != null && h[0].equalsIgnoreCase(name)) {
                return h[1];
            }
        }
        return null;
    }

    /**
     * The answer to a preflight of the file origin: 204 with these headers. The requested method
     * and headers are allowed as asked (Android would send the request with no preflight).
     */
    static List<String[]> preflightHeaders(String fileOrigin, List<String[]> requestHeaders) {
        List<String[]> out = new ArrayList<>();
        out.add(new String[] {"Access-Control-Allow-Origin", fileOrigin});
        out.add(new String[] {"Access-Control-Allow-Credentials", "true"});
        String method = header(requestHeaders, "Access-Control-Request-Method");
        out.add(new String[] {"Access-Control-Allow-Methods",
                method == null || method.trim().isEmpty() ? DEFAULT_METHODS : method.trim()});
        String asked = header(requestHeaders, "Access-Control-Request-Headers");
        if (asked != null && !asked.trim().isEmpty()) {
            out.add(new String[] {"Access-Control-Allow-Headers", asked.trim()});
        }
        String privateNetwork = header(requestHeaders, "Access-Control-Request-Private-Network");
        if ("true".equalsIgnoreCase(privateNetwork == null ? null : privateNetwork.trim())) {
            out.add(new String[] {"Access-Control-Allow-Private-Network", "true"});
        }
        out.add(new String[] {"Access-Control-Max-Age", PREFLIGHT_MAX_AGE});
        out.add(new String[] {"Vary", "Origin"});
        return out;
    }

    /**
     * A cross-origin response to the file origin, readable by it: the server's own CORS headers
     * are replaced by ones allowing the file origin with credentials, and every other header the
     * response has is exposed to the page. The other headers keep their order and repeats.
     */
    static List<String[]> responseHeaders(String fileOrigin, List<String[]> original) {
        List<String[]> out = new ArrayList<>();
        Set<String> exposed = new LinkedHashSet<>();
        if (original != null) {
            for (String[] h : original) {
                if (h == null || h.length != 2 || h[0] == null) continue;
                String name = h[0].toLowerCase(Locale.ROOT);
                if (name.equals("access-control-allow-origin")
                        || name.equals("access-control-allow-credentials")
                        || name.equals("access-control-expose-headers")) {
                    continue;
                }
                out.add(new String[] {h[0], h[1] == null ? "" : h[1]});
                // Set-Cookie is never readable by a page, with or without CORS.
                if (!name.equals("set-cookie") && !name.equals("set-cookie2")) exposed.add(name);
            }
        }
        out.add(new String[] {"Access-Control-Allow-Origin", fileOrigin});
        out.add(new String[] {"Access-Control-Allow-Credentials", "true"});
        if (!exposed.isEmpty()) {
            out.add(new String[] {"Access-Control-Expose-Headers", String.join(", ", exposed)});
        }
        return out;
    }
}
