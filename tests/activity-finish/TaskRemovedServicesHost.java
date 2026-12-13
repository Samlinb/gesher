/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
public final class TaskRemovedServicesHost {
    public static void main(String[] args) throws Exception {
        System.load(args[0]);
        // Constructed device settings, unrelated to the production service path.
        var hour = Class.forName("com.gesher.app.locale.SystemLocale").getDeclaredField("sIs24Hour");
        hour.setAccessible(true); hour.set(null, Boolean.TRUE);
        int checks = gesher.services.TaskRemovedServicesContractTest.contracts();
        System.out.println("Task removal services host all passed: " + checks + " checks");
        System.out.println("Production Java service and task managers; constructed parsed metadata and controlled native identity. No ART or Parcel transport claim.");
    }
}
