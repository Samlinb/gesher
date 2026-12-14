#!/usr/bin/env python3
"""Exercise the maintained report merger with a host JDK; no Android/GUI claim."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    source = (root / 'app/java/com/gesher/app/shell/AppShell.java').read_text(encoding='utf-8')
    start = source.index('    public static void completeInstalledApkInfo(')
    end = source.index('\n    /**', start)
    method = source[start:end]
    harness = r'''
import java.nio.file.*;
import java.nio.charset.StandardCharsets;
import java.util.Properties;
public class ReportContract {
METHOD
  static int checks;
  static void check(boolean value, String message) {
    if (!value) throw new AssertionError(message);
    checks++;
  }
  static String merge(Path report, Path receipt, String facts, String metadata) throws Exception {
    Files.writeString(report, facts); Files.writeString(receipt, metadata);
    completeInstalledApkInfo(report, receipt);
    return Files.readString(report);
  }
  static void reject(Path report, Path receipt, String facts, String metadata) throws Exception {
    Files.writeString(report, facts); Files.writeString(receipt, metadata);
    boolean rejected = false;
    try { completeInstalledApkInfo(report, receipt); }
    catch (IllegalArgumentException e) { rejected = true; }
    check(rejected, "invalid receipt accepted");
    check(Files.readString(report).equals(facts), "invalid receipt modified inspected facts");
  }
  public static void main(String[] args) throws Exception {
    Path directory = Path.of(args[0]);
    Path report = directory.resolve("report"), receipt = directory.resolve("receipt");
    String facts = "package=org.example.app\nversion_code=18\nicon=C:\\new\\test.ico\n"
        + "apk_sha256=0123456789abcdef\ninstalled_version_code=2\ninstalled_version_name=stale\n";
    String identity = "format=Gesher public shell v1\npackage=org.example.app\n";
    String result = merge(report, receipt, facts, identity + "version_code=18\nversion_name=\u05d2\u05e8\u05e1\u05d4\\nnext\n");
    check(result.contains("installed_version_code=18\n"), "actual installed version missing");
    check(result.contains("installed_version_name=\u05d2\u05e8\u05e1\u05d4 next\n"), "version name not preserved/sanitized");
    check(result.contains("icon=C:\\new\\test.ico\n"), "Windows icon path was unescaped");
    check(result.contains("apk_sha256=0123456789abcdef\n"), "snapshot digest changed");
    check(!result.contains("=stale") && !result.contains("installed_version_code=2\n"), "stale state retained");
    result = merge(report, receipt, facts, identity + "installed=false\n");
    check(!result.contains("installed_version_"), "uninstalled package reported installed");
    check(result.contains("version_code=18\n"), "selected APK version changed");
    reject(report, receipt, facts, identity.replace("org.example.app", "org.other.app") + "version_code=18\n");
    reject(report, receipt, facts, identity.replace("v1", "v2") + "version_code=18\n");
    reject(report, receipt, facts + "package=org.example.app\n", identity + "version_code=18\n");
    for (String code : new String[]{"-1", "+18", "018", "9223372036854775808", "n/a", ""})
      reject(report, receipt, facts, identity + "version_code=" + code + "\n");
    reject(report, receipt, "x".repeat(65537), identity + "version_code=18\n");
    reject(report, receipt, facts, identity + "x".repeat(4 * 1024 * 1024));
    System.out.println("PASS: " + checks + " installed APK report boundary checks");
  }
}
'''.replace('METHOD', method)
    with tempfile.TemporaryDirectory(prefix='gesher-apk-report-') as temporary:
        directory = Path(temporary)
        java = directory / 'ReportContract.java'
        java.write_text(harness, encoding='utf-8')
        suffix = '.exe' if (args.java_home / 'bin/javac.exe').exists() else ''
        subprocess.run([str(args.java_home / f'bin/javac{suffix}'), '-encoding', 'UTF-8', str(java)], check=True)
        subprocess.run([str(args.java_home / f'bin/java{suffix}'), '-cp', str(directory),
                        'ReportContract', str(directory)], check=True)


if __name__ == '__main__':
    main()
