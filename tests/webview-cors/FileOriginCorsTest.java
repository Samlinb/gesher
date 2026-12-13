package com.gesher.app.webview;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** FileOriginCors: which requests get CORS relief, and the headers that give it (issue #784). */
public final class FileOriginCorsTest {
    static final String FILE = "https://gesher-file.example";
    static int checks;

    static void check(boolean condition, String label) {
        if (!condition) throw new AssertionError(label);
        checks++;
    }

    static List<String[]> headers(String... nameValues) {
        List<String[]> out = new ArrayList<>();
        for (int i = 0; i < nameValues.length; i += 2) {
            out.add(new String[] {nameValues[i], nameValues[i + 1]});
        }
        return out;
    }

    static int count(List<String[]> headers, String name) {
        int n = 0;
        for (String[] h : headers) if (h[0].equalsIgnoreCase(name)) n++;
        return n;
    }

    public static void main(String[] args) {
        // Only the file origin's cross-origin requests.
        check(FileOriginCors.applies(FILE, FILE, "https://ravkavonline.co.il/api/useraccount/"),
                "file origin to another origin");
        check(FileOriginCors.applies(FILE, FILE, "http://192.168.1.2:8080/x"), "to a LAN http origin");
        check(!FileOriginCors.applies(FILE, FILE, FILE + "/android_asset/www/index.html"),
                "the file origin's own resources are same-origin");
        check(!FileOriginCors.applies(FILE, FILE, FILE), "the file origin itself");
        check(FileOriginCors.applies(FILE, FILE, FILE + ".evil.example/x"),
                "a look-alike host is another origin");
        check(!FileOriginCors.applies(FILE, "https://example.org", "https://ravkavonline.co.il/"),
                "a web page's requests are untouched");
        check(!FileOriginCors.applies(FILE, "null", "https://ravkavonline.co.il/"),
                "an opaque origin's requests are untouched");
        check(!FileOriginCors.applies(FILE, null, "https://ravkavonline.co.il/"),
                "a request with no Origin is untouched");
        check(!FileOriginCors.applies(FILE, FILE + "/", "https://ravkavonline.co.il/"),
                "the Origin header must be the exact origin");
        check(!FileOriginCors.applies(FILE, FILE, null), "no URL");
        check(!FileOriginCors.applies(null, FILE, "https://ravkavonline.co.il/"), "no file origin");

        // Header lookup is case-insensitive and tolerates malformed pairs.
        List<String[]> mixed = headers("origin", FILE, "X", "1");
        mixed.add(null);
        mixed.add(new String[] {"only-name"});
        check(FILE.equals(FileOriginCors.header(mixed, "Origin")), "case-insensitive lookup");
        check(FileOriginCors.header(mixed, "Missing") == null, "absent header");
        check(FileOriginCors.header(null, "Origin") == null, "no headers");

        // A preflight is OPTIONS with Access-Control-Request-Method; a page's OPTIONS is not.
        check(FileOriginCors.isPreflight("OPTIONS",
                headers("Origin", FILE, "access-control-request-method", "PUT")), "a preflight");
        check(!FileOriginCors.isPreflight("OPTIONS", headers("Origin", FILE)),
                "a page's own OPTIONS request reaches the server");
        check(!FileOriginCors.isPreflight("PUT",
                headers("Access-Control-Request-Method", "PUT")), "not OPTIONS");
        check(!FileOriginCors.isPreflight(null, null), "nothing");

        // A preflight is allowed as asked.
        List<String[]> pre = FileOriginCors.preflightHeaders(FILE, headers(
                "Origin", FILE, "Access-Control-Request-Method", "PUT",
                "Access-Control-Request-Headers", "content-type,x-csrftoken"));
        check(FILE.equals(FileOriginCors.header(pre, "Access-Control-Allow-Origin")),
                "preflight allows the file origin exactly (never *)");
        check("true".equals(FileOriginCors.header(pre, "Access-Control-Allow-Credentials")),
                "preflight allows credentials");
        check("PUT".equals(FileOriginCors.header(pre, "Access-Control-Allow-Methods")),
                "preflight allows the requested method");
        check("content-type,x-csrftoken".equals(
                FileOriginCors.header(pre, "Access-Control-Allow-Headers")),
                "preflight allows the requested headers");
        check(FileOriginCors.header(pre, "Access-Control-Allow-Private-Network") == null,
                "no private network grant unless asked");
        check(FileOriginCors.PREFLIGHT_MAX_AGE.equals(
                FileOriginCors.header(pre, "Access-Control-Max-Age")), "the answer is cached");
        List<String[]> bare = FileOriginCors.preflightHeaders(FILE, headers("Origin", FILE));
        check(FileOriginCors.DEFAULT_METHODS.equals(
                FileOriginCors.header(bare, "Access-Control-Allow-Methods")),
                "a preflight naming no method gets the usual methods");
        check(FileOriginCors.header(bare, "Access-Control-Allow-Headers") == null,
                "no headers allowed when none asked");
        List<String[]> lan = FileOriginCors.preflightHeaders(FILE, headers(
                "access-control-request-method", " POST ",
                "Access-Control-Request-Private-Network", "true"));
        check("POST".equals(FileOriginCors.header(lan, "Access-Control-Allow-Methods")),
                "requested method trimmed");
        check("true".equals(FileOriginCors.header(lan, "Access-Control-Allow-Private-Network")),
                "a private network preflight is allowed when asked");

        // A response: the server's CORS headers replaced, the rest kept and exposed.
        List<String[]> original = headers(
                "Content-Type", "application/json",
                "access-control-allow-origin", "null",
                "Access-Control-Allow-Credentials", "false",
                "Access-Control-Expose-Headers", "X-Old",
                "Set-Cookie", "a=1",
                "Set-Cookie", "b=2",
                "X-CSRFToken", "t",
                "x-csrftoken", "t2");
        List<String[]> out = FileOriginCors.responseHeaders(FILE, original);
        check(count(out, "Access-Control-Allow-Origin") == 1
                && FILE.equals(FileOriginCors.header(out, "Access-Control-Allow-Origin")),
                "one Allow-Origin, the file origin");
        check(count(out, "Access-Control-Allow-Credentials") == 1
                && "true".equals(FileOriginCors.header(out, "Access-Control-Allow-Credentials")),
                "one Allow-Credentials, true");
        check(count(out, "Set-Cookie") == 2, "repeated headers kept (cookies still set)");
        check("application/json".equals(FileOriginCors.header(out, "Content-Type")),
                "other headers kept");
        String exposed = FileOriginCors.header(out, "Access-Control-Expose-Headers");
        check(count(out, "Access-Control-Expose-Headers") == 1, "one Expose-Headers");
        check(Arrays.asList(exposed.split(", ")).equals(Arrays.asList("content-type", "x-csrftoken")),
                "every readable header exposed once, Set-Cookie and old CORS headers not: "
                        + exposed);
        check(out.get(0)[0].equals("Content-Type") && out.get(1)[0].equals("Set-Cookie"),
                "order kept");
        List<String[]> empty = FileOriginCors.responseHeaders(FILE, null);
        check(empty.size() == 2 && FileOriginCors.header(empty, "Access-Control-Expose-Headers") == null,
                "a response with no headers gets only the CORS pair");
        List<String[]> nullValue = FileOriginCors.responseHeaders(FILE,
                Arrays.asList(new String[] {"X-Empty", null}, null, new String[] {"bad"}));
        check("".equals(FileOriginCors.header(nullValue, "X-Empty")),
                "a null value becomes empty, malformed pairs dropped");

        // Fetch.enable: XHR and fetch only (preflights are XHR), at both stages; never a type
        // Fetch filters reject, never documents or other resources.
        String p = FileOriginCors.ENABLE_PARAMS;
        for (String type : new String[] {"XHR", "Fetch"}) {
            for (String stage : new String[] {"Request", "Response"}) {
                check(p.contains("{\"urlPattern\":\"*\",\"resourceType\":\"" + type
                        + "\",\"requestStage\":\"" + stage + "\"}"), type + " at " + stage);
            }
        }
        check(p.split("urlPattern", -1).length - 1 == 4, "four patterns");
        check(!p.contains("Preflight") && !p.contains("Other") && !p.contains("Document")
                && !p.contains("Script") && !p.contains("Image"),
                "no rejected or unneeded resource type");

        System.out.println("FileOriginCorsTest: " + checks + " checks passed");
    }
}
