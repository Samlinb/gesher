#!/usr/bin/env python3
"""Production desktop export/setting boundary on host Java; no service/ART claim."""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SUPPORT = r'''
package com.gesher.server;
import java.nio.file.*;
import java.util.*;
import java.nio.charset.StandardCharsets;
class Device { static String root; public static String dataDir() { return root; } }
class SystemServer { static boolean isProtectedDevice() { return true; } }
class ProtectedRuntime { static boolean enabled() { return true; } }
class ControlCenter { static final int MAX_QUEUED = 32; }
public class DesktopControlHost {
  static int checks;
  static void check(boolean okay) { ++checks; if (!okay) throw new AssertionError("check " + checks); }
  static void rejects(RunnableIo task) throws Exception {
    boolean rejected = false; try { task.run(); } catch (IllegalArgumentException | java.io.IOException e) { rejected = true; }
    check(rejected);
  }
  interface RunnableIo { void run() throws Exception; }
  public static void main(String[] args) throws Exception {
    Device.root = args[0]; Path system = Path.of(args[0], "system"); Files.createDirectories(system);
    DesktopControl.command(List.of("camera", "true"));
    DesktopControl.command(List.of("storage", "true", "D,E"));
    check(PrivateStateFile.read(system.resolve("camera.properties")).getProperty("image_picker_fallback").equals("true"));
    Properties proxy = new Properties(); proxy.setProperty("proxy", "localhost:8080");
    proxy.setProperty("secret", "DO_NOT_EXPORT"); proxy.setProperty("proxy.bad", "https://user:DO_NOT_EXPORT@host:443");
    PrivateStateFile.write(system.resolve("proxy.properties"), proxy);
    Files.writeString(system.resolve("accounts-secret"), "DO_NOT_EXPORT");
    Path queue = Files.createDirectory(system.resolve("control-panel-requests"));
    String name = "0000000000000000001-" + "a".repeat(32) + ".request";
    Files.writeString(queue.resolve(name), "example.app\n" + "a".repeat(32) + "\n");
    String state = DesktopControl.publicState("@desktop");
    check(state.equals(DesktopControl.publicState("@desktop")));
    Set<String> names = new HashSet<>();
    for (String line : state.split("\n")) {
      String[] fields = line.split("\t", -1); check(fields.length == 2);
      names.add(fields[0]); String value = new String(Base64.getDecoder().decode(fields[1]), StandardCharsets.ISO_8859_1);
      check(!value.contains("DO_NOT_EXPORT"));
    }
    check(names.equals(Set.of("camera.properties", "pc-storage.properties", "proxy.properties", "app-windows.properties", "request/" + name)));
    rejects(() -> DesktopControl.publicState("@panel-claim:../accounts-secret"));
    rejects(() -> DesktopControl.publicState("@accounts-secret"));
    check(Files.exists(system.resolve("accounts-secret")));
    DesktopControl.publicState("@panel-claim:" + name); check(!Files.exists(queue.resolve(name)));
    DesktopControl.command(List.of("storage", "false", "-"));
    check(PrivateStateFile.read(system.resolve("pc-storage.properties")).getProperty("pc_drives").isEmpty());
    rejects(() -> DesktopControl.command(List.of("storage", "true", "../C")));
    rejects(() -> DesktopControl.command(List.of("camera", "false", "extra")));
    rejects(() -> DesktopControl.command(List.of("accounts", "true")));
    System.out.println("desktop public state/command boundaries passed: " + checks);
  }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gesher-desktop-control-') as temporary:
        work = Path(temporary)
        support = work / 'DesktopControlHost.java'
        support.write_text(SUPPORT, encoding='utf-8')
        classes = work / 'classes'
        classes.mkdir()
        sources = [support, ROOT / 'app/java/com/gesher/server/DesktopControl.java',
                   ROOT / 'app/java/com/gesher/server/PrivateStateFile.java',
                   ROOT / 'app/java/com/gesher/server/PortableContext.java',
                   ROOT / 'app/java/com/gesher/net/ProxySetting.java']
        # Device is public because the production proxy class is another package.
        text = support.read_text(encoding='utf-8').replace('class Device { static String root; public static String dataDir() { return root; } }', '')
        support.write_text(text, encoding='utf-8')
        device = work / 'Device.java'
        device.write_text('package com.gesher.server; public class Device { static String root; public static String dataDir() { return root; } }', encoding='utf-8')
        sources.append(device)
        subprocess.run([str(args.java_home / 'bin/javac'), '-J-XX:-UsePerfData', '-encoding', 'UTF-8', '-d', str(classes), *map(str, sources)], check=True, timeout=60)
        subprocess.run([str(args.java_home / 'bin/java'), '-XX:-UsePerfData', '-cp', str(classes),
                        'com.gesher.server.DesktopControlHost', str(work / 'data')], check=True, timeout=30)


if __name__ == '__main__':
    main()
