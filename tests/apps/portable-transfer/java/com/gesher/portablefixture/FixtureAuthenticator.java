/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package com.gesher.portablefixture;

import android.accounts.*;
import android.app.Service;
import android.content.*;
import android.os.*;

public final class FixtureAuthenticator extends Service {
    private AbstractAccountAuthenticator authenticator;
    @Override public void onCreate() {
        super.onCreate();
        authenticator = new AbstractAccountAuthenticator(this) {
            @Override public Bundle editProperties(AccountAuthenticatorResponse r, String t) { return null; }
            @Override public Bundle addAccount(AccountAuthenticatorResponse r, String t, String a, String[] f, Bundle o) { return null; }
            @Override public Bundle confirmCredentials(AccountAuthenticatorResponse r, Account a, Bundle o) { return null; }
            @Override public Bundle getAuthToken(AccountAuthenticatorResponse r, Account a, String t, Bundle o) { return null; }
            @Override public String getAuthTokenLabel(String t) { return "Fixture token"; }
            @Override public Bundle updateCredentials(AccountAuthenticatorResponse r, Account a, String t, Bundle o) { return null; }
            @Override public Bundle hasFeatures(AccountAuthenticatorResponse r, Account a, String[] f) {
                Bundle b = new Bundle(); b.putBoolean(AccountManager.KEY_BOOLEAN_RESULT, false); return b;
            }
        };
    }
    @Override public IBinder onBind(Intent intent) { return authenticator.getIBinder(); }
}
