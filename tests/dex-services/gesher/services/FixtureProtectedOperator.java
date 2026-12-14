/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
package gesher.services;

import com.gesher.server.Device;
import com.gesher.server.Zygote;
import java.util.Arrays;
import java.util.Objects;
import java.util.Properties;

/** TestDEX-only entry through the production host-operator admission. */
final class FixtureProtectedOperator {
    private FixtureProtectedOperator() {}

    static String[] prepare(String[] args) {
        if (args.length == 0 || !args[args.length - 1].equals("--device-operator")) return args;
        Properties state = Device.read(Device.stateFile());
        if (state == null || !"true".equals(state.getProperty(Device.STATE_PROTECTED))
                || !Objects.equals(System.getenv("GESHER_BINDER"), state.getProperty(Device.STATE_DEVICE))
                || !Zygote.nativePrepareProtectedOperator(Device.pid(state, Device.BINDERD),
                        Device.startTime(state, Device.BINDERD))) {
            throw new SecurityException("Could not verify the protected fixture operator device");
        }
        return Arrays.copyOf(args, args.length - 1);
    }
}
