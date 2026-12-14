#!/usr/bin/env python3
# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
"""Exercise the complete production cohost retirement service on a host JVM.

Binder transport/identity, parcel descriptors and application execution are
declared boundaries. Production transaction dispatch, authorization, admission,
promotion, callbacks and thread synchronization run unchanged. The installed
Windows regression separately proves retirement of the real process objects/job.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STUBS = {
    'android/os/IBinder.java': '''package android.os;
public interface IBinder {
    int FIRST_CALL_TRANSACTION=1;
    interface DeathRecipient { void binderDied(); }
    boolean transact(int code,Parcel in,Parcel out,int flags)throws RemoteException;
    void linkToDeath(DeathRecipient recipient,int flags)throws RemoteException;
    boolean unlinkToDeath(DeathRecipient recipient,int flags);
}''',
    'android/os/Binder.java': '''package android.os;
public class Binder implements IBinder {
    private static final ThreadLocal<Integer> UID=ThreadLocal.withInitial(()->2000);
    public Binder(){} public Binder(String descriptor){}
    public static int getCallingUid(){return UID.get();}
    public static void setCallingUid(int uid){UID.set(uid);}
    protected boolean onTransact(int code,Parcel in,Parcel out,int flags)throws RemoteException{return false;}
    public boolean transact(int code,Parcel in,Parcel out,int flags)throws RemoteException{return onTransact(code,in,out,flags);}
    public void linkToDeath(DeathRecipient recipient,int flags){}
    public boolean unlinkToDeath(DeathRecipient recipient,int flags){return true;}
}''',
    'android/os/Parcel.java': '''package android.os;
public final class Parcel {
    private final java.util.List<Object> values=new java.util.ArrayList<>(); private int at;
    public static Parcel obtain(){return new Parcel();}
    public void recycle(){values.clear();}
    public void writeInterfaceToken(String token){writeString(token);}
    public void enforceInterface(String token){if(!token.equals(readString()))throw new SecurityException("descriptor");}
    public void enforceNoDataAvail(){if(at!=values.size())throw new IllegalArgumentException("trailing data");}
    public void writeNoException(){values.add(Boolean.TRUE);}
    public void readException(){if(!Boolean.TRUE.equals(values.get(at++)))throw new AssertionError("reply");}
    public void writeString(String value){values.add(value);}
    public String readString(){return (String)values.get(at++);}
    public void writeStringArray(String[] value){values.add(value);}
    public String[] createStringArray(){return (String[])values.get(at++);}
    public void writeStrongBinder(IBinder value){values.add(value);}
    public IBinder readStrongBinder(){return (IBinder)values.get(at++);}
    public void writeTypedObject(ParcelFileDescriptor value,int flags){values.add(value);}
    public ParcelFileDescriptor readTypedObject(Object creator){return (ParcelFileDescriptor)values.get(at++);}
    public void writeInt(int value){values.add(value);}
    public int readInt(){return (Integer)values.get(at++);}
}''',
    'android/os/ParcelFileDescriptor.java': '''package android.os;
public final class ParcelFileDescriptor implements AutoCloseable {
    public static final Object CREATOR=new Object(); private final int fd;
    private ParcelFileDescriptor(int value){fd=value;}
    public static ParcelFileDescriptor adoptFd(int value){return new ParcelFileDescriptor(value);}
    public int getFd(){return fd;} public void close(){}
}''',
    'android/os/Process.java': 'package android.os; public final class Process {public static final int SHELL_UID=2000;}',
    'android/os/RemoteException.java': 'package android.os; public class RemoteException extends Exception {}',
    'android/os/ServiceManager.java': '''package android.os;
public final class ServiceManager {
    public static IBinder service;
    public static void addService(String name,IBinder value){service=value;}
    public static IBinder checkService(String name){return service;}
}''',
    'android/os/SystemClock.java': '''package android.os;
public final class SystemClock {
    public static long uptimeMillis(){return System.nanoTime()/1000000;}
    public static void sleep(long millis){
        try{Thread.sleep(millis);}catch(InterruptedException e){Thread.currentThread().interrupt();throw new AssertionError(e);}
    }
}''',
}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--java-home', required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='gesher-cohost-retirement-') as directory:
        work = Path(directory)
        sources = []
        for name, source in STUBS.items():
            path = work / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source, encoding='utf-8')
            sources.append(path)
        for name, source in (
                ('CohostOwnerService.java', ROOT / 'app/java/com/gesher/server/CohostOwnerService.java'),
                ('CohostRetirementHost.java', ROOT / 'tests/standalone/CohostRetirementHost.java.in')):
            path = work / name
            path.write_text(source.read_text(encoding='utf-8'), encoding='utf-8')
            sources.append(path)
        subprocess.run([str(args.java_home / 'bin/javac'), '-encoding', 'UTF-8',
                        '-d', str(work), *map(str, sources)], check=True, timeout=60)
        subprocess.run([str(args.java_home / 'bin/java'), '-cp', str(work),
                        'com.gesher.server.CohostRetirementHost'], check=True, timeout=30)


if __name__ == '__main__':
    main()
