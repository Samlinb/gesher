/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.server;

import java.io.FileNotFoundException;
import java.util.Properties;

public final class PortableContextHost {
    private static int checks;
    private static void check(boolean value) { checks++; if (!value) throw new AssertionError(checks); }
    private static void refused(String id) throws Exception {
        try { PortableContext.documentPath(id); throw new AssertionError("Foreign document accepted"); }
        catch (FileNotFoundException expected) { checks++; }
    }
    public static void main(String[] args) throws Exception {
        String mode = args[0];
        if (mode.equals("invalid")) {
            try { PortableContext.current(); throw new AssertionError("Malformed context accepted"); }
            catch (SecurityException expected) { System.out.println("Malformed portable context refused"); return; }
        }
        boolean portable = !mode.equals("ordinary"), legacy = !mode.equals("imported");
        String path = "/Users/desktop/document.txt", receipt = "101:2:/app/base.apk:signer";
        String id = PortableContext.documentId(path), approved = PortableContext.receipt(receipt);
        check(portable == (PortableContext.current() != null));
        check(PortableContext.acceptsLegacy() == legacy);
        check(PortableContext.documentPath(id).equals(path));
        check(PortableContext.matchesReceipt(approved, receipt));
        check(PortableContext.matchesReceipt(receipt, receipt) == legacy);
        check(!PortableContext.matchesReceipt("pc-ffffffffffffffffffffffffffffffff:" + receipt, receipt));
        refused("pc-ffffffffffffffffffffffffffffffff:" + path);
        refused("relative"); refused(null);
        if (legacy) check(PortableContext.documentPath(path).equals(path)); else refused(path);
        Properties old = new Properties(); old.setProperty("pc_storage_enabled", "true"); old.setProperty("pc_drives", "C");
        check(PortableContext.acceptsSettings(old) == legacy);
        check(old.getProperty("pc_storage_enabled").equals("true")); // Stored choices are preserved.
        PortableContext.bindSettings(old);
        check(PortableContext.acceptsSettings(old));
        if (portable) {
            old.setProperty("portable_context", "ffffffffffffffffffffffffffffffff");
            check(!PortableContext.acceptsSettings(old));
            check(id.startsWith("pc-" + PortableContext.current() + ":/"));
        } else check(id.equals(path) && approved.equals(receipt));
        check(!PortableContext.matchesReceipt(approved, receipt + "-new-apk"));
        System.out.println(mode + " Windows consent contracts: " + checks + " passed");
    }
}
