# A small HTTP and HTTPS server on 127.0.0.1 for the WebView tests
# (tests/windows/tracks/37-webview.ps1, docs/webview.md), on threads of the
# test's process:
#   http://127.0.0.1:<HttpPort>/auth   Basic authentication (user "gesher",
#                                      password "secret", realm "gesher-test")
#   http://127.0.0.1:<HttpPort>/post   echoes a POST body in the page title
#   http://127.0.0.1:<HttpPort>/intent-source/<case>  a page-driven intent anchor
#   http://127.0.0.1:<HttpPort>/intent-target/<case>  its explicit HTTP fallback
#   https://127.0.0.1:<HttpsPort>/     a self-signed certificate; asks for a
#                                      client certificate and says whether it
#                                      got one in the page title
#   [GesherWebTestServer]::Start() returns "httpPort httpsPort"; Stop() ends it.
if (-not ('GesherWebTestServer' -as [type])) {
  Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Collections.Generic;
using System.Net;
using System.Net.Security;
using System.Net.Sockets;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Threading;
public static class GesherWebTestServer {
  static TcpListener http, https;
  static readonly Dictionary<string, int> downloadRequests = new Dictionary<string, int>();
  static X509Certificate2 cert;
  public static volatile string Log = "";
  static void Say(string s) { lock (typeof(GesherWebTestServer)) Log += s + "\n"; }

  public static string Start() {
    lock (downloadRequests) downloadRequests.Clear();
    using (var rsa = RSA.Create(2048)) {
      var req = new CertificateRequest("CN=127.0.0.1", rsa, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1);
      var san = new SubjectAlternativeNameBuilder();
      san.AddIpAddress(IPAddress.Loopback);
      req.CertificateExtensions.Add(san.Build());
      using (var self = req.CreateSelfSigned(DateTimeOffset.UtcNow.AddDays(-1), DateTimeOffset.UtcNow.AddDays(7))) {
        // (X509CertificateLoader is .NET 9's; pwsh 7.4 runs on .NET 8.)
#pragma warning disable SYSLIB0057
        cert = new X509Certificate2(self.Export(X509ContentType.Pfx, "gesher"), "gesher",
            X509KeyStorageFlags.Exportable);
#pragma warning restore SYSLIB0057
      }
    }
    http = new TcpListener(IPAddress.Loopback, 0); http.Start();
    https = new TcpListener(IPAddress.Loopback, 0); https.Start();
    new Thread(() => Accept(http, false)) { IsBackground = true }.Start();
    new Thread(() => Accept(https, true)) { IsBackground = true }.Start();
    return ((IPEndPoint)http.LocalEndpoint).Port + " " + ((IPEndPoint)https.LocalEndpoint).Port;
  }

  public static void Stop() {
    try { http.Stop(); } catch (Exception) {}
    try { https.Stop(); } catch (Exception) {}
  }

  static void Accept(TcpListener l, bool tls) {
    while (true) {
      TcpClient c;
      try { c = l.AcceptTcpClient(); } catch (Exception) { return; }
      new Thread(() => Serve(c, tls)) { IsBackground = true }.Start();
    }
  }

  static string ReadLine(Stream s) {
    var b = new StringBuilder();
    int ch;
    while ((ch = s.ReadByte()) >= 0) {
      if (ch == '\n') break;
      if (ch != '\r') b.Append((char)ch);
    }
    return ch < 0 && b.Length == 0 ? null : b.ToString();
  }

  static void Serve(TcpClient c, bool tls) {
    try {
      using (c) {
        Stream s = c.GetStream();
        string clientCert = "none";
        if (tls) {
          var ssl = new SslStream(s, false, (o, cc, chain, errors) => true);
          ssl.AuthenticateAsServer(cert, true, SslProtocols.Tls12, false);
          if (ssl.RemoteCertificate != null) clientCert = ssl.RemoteCertificate.Subject;
          s = ssl;
        }
        while (true) {
          string line = ReadLine(s);
          if (string.IsNullOrEmpty(line)) return;
          string[] parts = line.Split(' ');
          string method = parts[0], path = parts.Length > 1 ? parts[1] : "/";
          string auth = null; int length = 0;
          bool expectContinue = false, chunked = false;
          string h;
          while (!string.IsNullOrEmpty(h = ReadLine(s))) {
            int colon = h.IndexOf(':');
            if (colon <= 0) continue;
            string name = h.Substring(0, colon).Trim().ToLowerInvariant(), value = h.Substring(colon + 1).Trim();
            if (name == "authorization") auth = value;
            if (name == "content-length") int.TryParse(value, out length);
            if (name == "expect") expectContinue = value.Equals("100-continue", StringComparison.OrdinalIgnoreCase);
            if (name == "transfer-encoding") chunked = value.IndexOf("chunked", StringComparison.OrdinalIgnoreCase) >= 0;
          }
          if (path == "/auth-download/largepost") Say("auth fixture largepost headers " + method
              + " length=" + length + " expect_continue=" + expectContinue + " chunked=" + chunked);
          var body = new byte[length];
          for (int read = 0; read < length;) { int n = s.Read(body, read, length - read); if (n <= 0) break; read += n; }
          Say((tls ? "https " : "http ") + method + " " + path + (auth != null ? " (authorization)" : "") + (length > 0 ? (path == "/auth-download/largepost" ? " body_bytes " + length : " body " + Encoding.UTF8.GetString(body)) : ""));
          int status = 200; string extra = "", markup = ""; string title;
          string contentType = "text/html; charset=utf-8";
          if (!tls && (path == "/http200-truncated" || path == "/http500-truncated")) {
            byte[] partial = Encoding.ASCII.GetBytes("HTTP/1.1 "
                + (path.Contains("500") ? "500 Internal Server Error" : "200 OK")
                + "\r\nContent-Type: text/html\r\nContent-Length: 10000\r\nConnection: close\r\n\r\n<html><title>truncated fixture</title>");
            s.Write(partial, 0, partial.Length); s.Flush(); return;
          }
          if (!tls && path == "/network-failure") return;
          if (tls) {
            title = "tls client certificate: " + clientCert;
          } else if (path.StartsWith("/auth-download-source/")) {
            string name = path.Substring("/auth-download-source/".Length);
            title = "auth source " + name;
            string target = name == "redirect" ? "/auth-download-redirect" : "/auth-download/" + name;
            markup = name == "post" || name == "largepost"
                ? "<form id='auth-form' method='post' action='" + target + "'><textarea id='auth-payload' name='payload'>original+body</textarea></form>"
                : "<a id='auth-download' href='" + target + "'>authenticated download</a>";
          } else if (path == "/auth-download-redirect") {
            status = 302; title = "authentication redirect";
            extra = "Location: /auth-download/redirect\r\n";
          } else if (path.StartsWith("/auth-download/")) {
            string name = path.Substring("/auth-download/".Length);
            string want = "Basic " + Convert.ToBase64String(Encoding.ASCII.GetBytes("download:secret-" + name));
            bool accepted = auth == want;
            Say("auth fixture " + name + " " + method + " accepted=" + accepted);
            if (accepted) {
              if (name == "post" && (method != "POST" || Encoding.UTF8.GetString(body) != "payload=original%2Bbody")) {
                throw new InvalidOperationException("Authentication changed original POST method or body");
              }
              if (name == "largepost") {
                if (method != "POST" || body.Length != (2 << 20) + 8
                    || Encoding.ASCII.GetString(body, 0, 8) != "payload=") {
                  throw new InvalidOperationException("Authentication changed large POST method or length");
                }
                for (int i = 8; i < body.Length; i++) if (body[i] != (byte)'x') {
                  throw new InvalidOperationException("Authentication changed large POST content");
                }
              }
              title = "auth payload";
              contentType = "application/octet-stream";
              extra = "Content-Disposition: attachment; filename=auth-" + name + ".bin\r\n";
            } else {
              status = 401; title = "auth denied " + name;
              extra = "WWW-Authenticate: Basic realm=\"gesher-auth-" + name + "\"\r\n";
            }
          } else if (path.StartsWith("/download-source/")) {
            string name = path.Substring("/download-source/".Length);
            title = "download source " + name;
            string target = name.StartsWith("repeat-") ? "/download-repeat/" + name
                : name == "redirect" ? "/download-redirect" : "/download-file/" + name;
            markup = "<iframe name='download-frame'></iframe><a id='download' "
                + (name == "repeat-frame" ? "target='download-frame' " : "")
                + "href='" + target + "'>download</a>";
          } else if (path.StartsWith("/download-repeat/")) {
            int count;
            lock (downloadRequests) {
              downloadRequests.TryGetValue(path, out count);
              downloadRequests[path] = ++count;
            }
            Say("download repeat " + path + " request " + count);
            if (count > 1) return; // Exact same URL now has a real failed request.
            title = "download payload";
            contentType = "application/octet-stream";
            extra = "Content-Disposition: attachment; filename=fixture.bin\r\n";
          } else if (path == "/download-redirect") {
            status = 302; title = "redirect";
            extra = "Location: /download-file/attachment\r\n";
          } else if (path.StartsWith("/download-file/")) {
            title = "download payload";
            contentType = "application/octet-stream";
            if (path.EndsWith("/attachment")) extra = "Content-Disposition: attachment; filename=fixture.bin\r\n";
            if (path.EndsWith("/auth")) {
              string want = "Basic " + Convert.ToBase64String(Encoding.ASCII.GetBytes("download:secret"));
              if (auth == want) {
                extra = "Content-Disposition: attachment; filename=authenticated.bin\r\n";
              } else {
                status = 401; title = "download auth needed";
                contentType = "text/html; charset=utf-8";
                extra = "WWW-Authenticate: Basic realm=\"gesher-download\"\r\n";
              }
            }
          } else if (path.StartsWith("/auth")) {
            string want = "Basic " + Convert.ToBase64String(Encoding.ASCII.GetBytes("gesher:secret"));
            if (auth == want) { title = "auth ok"; }
            else { status = 401; title = "auth needed"; extra = "WWW-Authenticate: Basic realm=\"gesher-test\"\r\n"; }
          } else if (path.StartsWith("/post")) {
            title = method + " " + Encoding.UTF8.GetString(body);
          } else if (path.StartsWith("/intent-source/")) {
            string name = path.Substring("/intent-source/".Length);
            if (name != "default" && name != "explicit" && name != "veto") {
              status = 404; title = "unknown intent case";
            } else {
              title = "intent source " + name;
              string fallback = "http://127.0.0.1:" + ((IPEndPoint)http.LocalEndpoint).Port
                  + "/intent-target/" + name;
              string intent = "intent://fixture/" + name + "#Intent;scheme=gesher-webview-test;"
                  + "S.browser_fallback_url=" + Uri.EscapeDataString(fallback) + ";end";
              markup = "<a id='intent' href='" + WebUtility.HtmlEncode(intent) + "'>open intent</a>"
                  + "<script>function runIntent(){document.getElementById('intent').click();}</script>";
            }
          } else if (path.StartsWith("/intent-target/")) {
            title = "intent target " + path.Substring("/intent-target/".Length);
          } else if (path.StartsWith("/favicon")) {
            status = 404; title = "none";
          } else {
            title = "hello";
          }
          byte[] page = Encoding.UTF8.GetBytes("<!doctype html><html><head><title>" + WebUtility.HtmlEncode(title)
              + "</title></head><body style='background:#ffff00'>" + WebUtility.HtmlEncode(title) + markup + "</body></html>");
          string head = "HTTP/1.1 " + status + (status == 200 ? " OK" : status == 401 ? " Unauthorized" : " Not Found")
              + "\r\nContent-Type: " + contentType + "\r\nContent-Length: " + page.Length
              + "\r\nCache-Control: no-store\r\n" + extra + "\r\n";
          byte[] hb = Encoding.ASCII.GetBytes(head);
          s.Write(hb, 0, hb.Length); s.Write(page, 0, page.Length); s.Flush();
        }
      }
    } catch (Exception e) {
      Say("error: " + e.GetType().Name + ": " + e.Message);
    }
  }
}
'@
}
