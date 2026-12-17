/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 */
package android.nfc;

import android.app.SystemServiceRegistry;
import android.content.Context;

/**
 * The NFC module's initializer, which SystemServiceRegistry's static initializer calls
 * (framework.jar compiles against the module's API stubs and does not contain it). It
 * registers {@link NfcManager} as {@code nfc}; its adapter is null on a PC without a
 * reader Gesher counts as NFC, as on a device that has none
 * (docs/decisions/0099-nfc-reader-mode-over-pcsc.md).
 */
public final class NfcFrameworkInitializer {
    private NfcFrameworkInitializer() {
    }

    public static void registerServiceWrappers() {
        SystemServiceRegistry.registerContextAwareService(Context.NFC_SERVICE,
                NfcManager.class,
                (SystemServiceRegistry.ContextAwareServiceProducerWithoutBinder<NfcManager>)
                        NfcManager::new);
    }
}
