#!/usr/bin/env python3
"""Production document ID compatibility across D: desktop to C: service migration.

The Zygote path translator and configured runtime drive are explicit fixtures;
no Windows filesystem, service identity or native access claim is made.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HOST = r'''
package com.gesher.server;
import java.io.File;
import java.lang.reflect.Method;
class Zygote {
    static String windowsPath(String path) {
        if (path.startsWith("/mnt/unc/")) return "\\\\" + path.substring(9).replace('/', '\\');
        if (path.matches("/mnt/[a-zA-Z](?:/.*)?")) return Character.toUpperCase(path.charAt(5)) + ":" + (path.length() == 6 ? "\\" : path.substring(6).replace('/', '\\'));
        return "C:" + path.replace('/', '\\');
    }
    static String fromWindowsPath(String path) {
        String p = path.replace('\\', '/');
        if (p.startsWith("//")) return "/mnt/unc/" + p.substring(2);
        if (p.length() > 2 && p.charAt(1) == ':') return p.charAt(0) == 'C' ? p.substring(2) : "/mnt/" + Character.toLowerCase(p.charAt(0)) + p.substring(2);
        return p;
    }
}
public class DesktopDocumentPathsHost {
    static class GuestFile extends File { final String guest; GuestFile(String path) { super(path); guest = path; } public String getPath() { return guest; } }
    static int checks;
    static void eq(String actual, String expected) {
        ++checks; if (!expected.equals(actual)) throw new AssertionError(actual + " != " + expected);
    }
    public static void main(String[] args) throws Exception {
        eq(DesktopFiles.windows(new GuestFile("/documents/report.pdf")), "D:\\documents\\report.pdf");
        eq(DesktopFiles.windows(new GuestFile("/mnt/c/documents/report.pdf")), "C:\\documents\\report.pdf");
        eq(DesktopFiles.windows(new GuestFile("/mnt/d/documents/report.pdf")), "D:\\documents\\report.pdf");
        eq(DesktopFiles.windows(new GuestFile("/mnt/unc/server/share/report.pdf")), "\\\\server\\share\\report.pdf");
        eq(DesktopFiles.fromSelection("C:\\documents\\report.pdf"), "/mnt/c/documents/report.pdf");
        eq(DesktopFiles.fromSelection("D:\\documents\\report.pdf"), "/mnt/d/documents/report.pdf");
        eq(DesktopFiles.fromSelection("C:\\"), "/mnt/c");
        eq(DesktopFiles.fromSelection("\\\\server\\share\\report.pdf"), "/mnt/unc/server/share/report.pdf");
        Method canonical = DesktopFiles.class.getDeclaredMethod("canonical", String.class, String.class);
        canonical.setAccessible(true);
        eq((String) canonical.invoke(null, "D:\\documents\\report.pdf", "/documents/report.pdf"), "/documents/report.pdf");
        eq((String) canonical.invoke(null, "D:\\documents\\child.pdf", "/documents"), "/documents/child.pdf");
        eq((String) canonical.invoke(null, "D:\\", "/"), "/");
        eq((String) canonical.invoke(null, "C:\\documents\\report.pdf", "/mnt/c/documents/report.pdf"), "/mnt/c/documents/report.pdf");
        System.out.println("desktop original document namespace passed: " + checks);
    }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gesher-document-drive-') as temporary:
        work = Path(temporary)
        host = work / 'DesktopDocumentPathsHost.java'
        host.write_text(HOST, encoding='utf-8')
        subprocess.run([str(args.java_home / 'bin/javac'), '-J-XX:-UsePerfData', '-encoding', 'UTF-8', '-d', str(work),
                        str(host), str(ROOT / 'app/java/com/gesher/server/DesktopFiles.java')], check=True, timeout=60)
        environment = dict(os.environ, GESHER_DESKTOP_RESOURCES='fixture-only', GESHER_DOCUMENTS_DRIVE='D')
        subprocess.run([str(args.java_home / 'bin/java'), '-XX:-UsePerfData', '-cp', str(work),
                        'com.gesher.server.DesktopDocumentPathsHost'], env=environment, check=True, timeout=30)


if __name__ == '__main__':
    main()
