# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Per-app storage uses only the exact package directory in Gesher's profile.
# Slow filesystem enumeration and clearing run in .NET worker tasks, not WPF.
if (-not ('Gesher.AppStorage' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Threading.Tasks;

namespace Gesher {
    public sealed class AppStorageResult {
        public long TotalBytes;
        public long CacheBytes;
        public bool Limited;
    }

    public static class AppStorage {
        private const int MaxVisited = 250000;
        private static bool IsLink(FileSystemInfo info) {
            try { return (info.Attributes & FileAttributes.ReparsePoint) != 0; }
            catch (Exception) { return true; }
        }

        private static void Scan(string baseDir, string root, AppStorageResult result, bool cacheBranch,
                                 ref int visited) {
            var pending = new Stack<Tuple<string, bool>>();
            pending.Push(Tuple.Create(root, cacheBranch));
            while (pending.Count != 0) {
                var item = pending.Pop();
                if (++visited > MaxVisited) { result.Limited = true; return; }
                try {
                    var dir = new DirectoryInfo(item.Item1);
                    if (!dir.Exists) continue;
                    if (IsLink(dir)) { result.Limited = true; continue; }
                    foreach (var child in dir.EnumerateFileSystemInfos()) {
                        if (++visited > MaxVisited) { result.Limited = true; return; }
                        if (IsLink(child)) { result.Limited = true; continue; }
                        var nested = item.Item2 ||
                            (string.Equals(dir.FullName, baseDir, StringComparison.OrdinalIgnoreCase) &&
                             (child.Name.Equals("cache", StringComparison.OrdinalIgnoreCase) ||
                              child.Name.Equals("code_cache", StringComparison.OrdinalIgnoreCase)));
                        var directory = child as DirectoryInfo;
                        if (directory != null) pending.Push(Tuple.Create(directory.FullName, nested));
                        else {
                            var file = child as FileInfo;
                            if (file == null) continue;
                            try {
                                var bytes = file.Length;
                                result.TotalBytes += bytes;
                                if (nested) result.CacheBytes += bytes;
                            } catch (IOException) { result.Limited = true; }
                        }
                    }
                } catch (UnauthorizedAccessException) { result.Limited = true; }
                  catch (IOException) { result.Limited = true; }
            }
        }

        public static Task<AppStorageResult> MeasureAsync(string appDir) {
            return Task.Run(() => {
                var result = new AppStorageResult();
                int visited = 0;
                try {
                    var attributes = File.GetAttributes(appDir);
                    if ((attributes & FileAttributes.Directory) == 0 ||
                        (attributes & FileAttributes.ReparsePoint) != 0) result.Limited = true;
                    else Scan(Path.GetFullPath(appDir), appDir, result, false, ref visited);
                } catch (FileNotFoundException) { }
                  catch (DirectoryNotFoundException) { }
                  catch (UnauthorizedAccessException) { result.Limited = true; }
                  catch (IOException) { result.Limited = true; }
                return result;
            });
        }

        // Delete contents of cache and code_cache only, never files or app databases.
        // Skip symlinks and reparse points rather than following them into host paths.
        public static Task<bool> ClearCacheAsync(string appDir) {
            return Task.Run(() => {
                try {
                    var attributes = File.GetAttributes(appDir);
                    if ((attributes & FileAttributes.Directory) == 0 ||
                        (attributes & FileAttributes.ReparsePoint) != 0) return false;
                } catch (FileNotFoundException) { return true; }
                  catch (DirectoryNotFoundException) { return true; }
                  catch (UnauthorizedAccessException) { return false; }
                  catch (IOException) { return false; }
                bool success = true;
                foreach (string folder in new [] {"cache", "code_cache"}) {
                    var cache = Path.Combine(appDir, folder);
                    if (!Directory.Exists(cache)) continue;
                    var root = new DirectoryInfo(cache);
                    if (IsLink(root)) { success = false; continue; }
                    var stack = new Stack<Tuple<DirectoryInfo, bool>>();
                    stack.Push(Tuple.Create(root, false));
                    int visited = 0;
                    while (stack.Count != 0) {
                        if (++visited > MaxVisited) { success = false; break; }
                        var item = stack.Pop();
                        if (item.Item2) {
                            if (!string.Equals(item.Item1.FullName, root.FullName, StringComparison.OrdinalIgnoreCase)) {
                                try { item.Item1.Delete(false); }
                                catch (Exception) { success = false; }
                            }
                            continue;
                        }
                        if (IsLink(item.Item1)) { success = false; continue; }
                        stack.Push(Tuple.Create(item.Item1, true));
                        try {
                            foreach (var child in item.Item1.EnumerateFileSystemInfos()) {
                                if (++visited > MaxVisited) { success = false; break; }
                                if (IsLink(child)) { success = false; continue; }
                                var dir = child as DirectoryInfo;
                                if (dir != null) stack.Push(Tuple.Create(dir, false));
                                else {
                                    try { ((FileInfo)child).Delete(); }
                                    catch (Exception) { success = false; }
                                }
                            }
                        } catch (Exception) { success = false; }
                    }
                }
                return success;
            });
        }
    }
}
'@
}

function Get-GesherAppProfileDirectory([string]$profile,[string]$package) {
    if ($package -cnotmatch '\A[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z_][A-Za-z0-9_]*)+\z' -or
        $package.Length -gt 255) { throw "Invalid Android package identifier" }
    return [IO.Path]::GetFullPath((Join-Path $profile ("data/data/" + $package)))
}

function Format-GesherDataSize([long]$bytes) {
    if ($bytes -lt 1024) { return "$bytes B" }
    if ($bytes -lt 1048576) { return ('{0:N1} KB' -f ($bytes / 1024.0)) }
    if ($bytes -lt 1073741824) { return ('{0:N1} MB' -f ($bytes / 1048576.0)) }
    return ('{0:N2} GB' -f ($bytes / 1073741824.0))
}
