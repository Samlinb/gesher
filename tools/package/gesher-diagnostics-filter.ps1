# Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
# Runs only on collected copies. Never falls back to copying an unfiltered file.
function Write-FilteredDiagnostics([string] $Source, [string] $Destination, [bool] $CollectionComplete) {
    if (-not ('GesherDiagnosticsFilter' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Text;
using System.Text.RegularExpressions;
public static class GesherDiagnosticsFilter {
    // Timeouts and bounded lines apply to untrusted application log text.
    static Regex Pattern(string value, bool compiled = true) {
        return new Regex(value, RegexOptions.IgnoreCase | RegexOptions.CultureInvariant | RegexOptions.Singleline |
                         (compiled ? RegexOptions.Compiled : RegexOptions.None),
                         TimeSpan.FromSeconds(1));
    }
    const string Keys = @"[\w.\-]*(?:token|secret|password|passwd|cookie|authorization|auth|credential|credentials|sessionid|session_id|apikey|api_key|api-key|email|phone|ssid|bssid|username|user_name|user|account|android[_ -]?id|imei|imsi|serial|device[_ -]?id|computername|hostname|name|address|latitude|longitude)(?:\(\))?[""']?";
    static readonly Regex Fields = Pattern(@"(?<![\w.\-])(?:" + Keys + @"\s*[:=]\s*|--" + Keys + @"\s+)");
    static readonly Regex PrivateKey = Pattern(@"-----BEGIN [A-Z ]*PRIVATE KEY-----");
    static readonly Regex BareScheme = Pattern(@"\b(?:Bearer|Basic|account64)\s*$");
    static readonly Regex[] Rules = new Regex[] {
        Pattern(@"\beyJ[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\b"),
        Pattern(@"\b(?:ya29\.|aas_et/|oauth2_4/|1//)[^\s<>""']+"),
        Pattern(@"\b(?:Bearer|Basic)\s+.*|\baccount64\s+.*"),
        Pattern(@"\b(?:[A-Z][A-Z0-9+.-]*://|mailto:|tel:).*"),
        // A path may contain spaces and unquoted personal document names.
        // Keep the diagnostic before it; discard the entire path-bearing tail.
        Pattern(@"(?:\b[A-Z]:[\\/]|\\\\|\\(?:Device\\|Users\\|\?\?\\)|(?<!\w)[\p{L}\p{N}_.-]+\\|(?<![\w/])/(?![/*])).*"),
        Pattern(@"(?<![\p{L}\p{N}._%+\-])[\p{L}\p{N}._%+\-]+@[\p{L}\p{N}.\-]+"),
        Pattern(@"S-1-(?:5-21|12-1)(?:-\d+)+"),
        Pattern(@"(?<!\w)(?:\d{1,3}\.){3}\d{1,3}(?!\w)"),
        Pattern(@"(?<![\w:])[0-9a-f:]*::[0-9a-f:]*(?:%\w+)?(?![\w:])"),
        Pattern(@"\b(?:[0-9a-f]{1,4}:){3,7}[0-9a-f]{1,4}(?:%\w+)?\b"),
        Pattern(@"\b(?:[0-9a-f]{2}[-:]){5}[0-9a-f]{2}\b"),
        Pattern(@"\b[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}\b"),
        Pattern(@"\b[0-9a-f]{32,}\b"),
        Pattern(@"(?<![\p{L}\p{N}_])\+?\d(?:[ \t().+\-]*\d){6,}(?![\p{L}\p{N}_])")
    };
    static readonly Regex UnicodeEscape = Pattern(@"\\u([0-9a-f]{4})");
    static Regex[] IdentityRules(string[] identities) {
        var rules = new System.Collections.Generic.List<Regex>();
        foreach (string identity in identities) {
            if (!String.IsNullOrWhiteSpace(identity))
                rules.Add(Pattern(@"(?<![\p{L}\p{N}_])" + Regex.Escape(identity) + @"(?![\p{L}\p{N}_])", false));
        }
        return rules.ToArray();
    }
    public static string Redact(string line, string[] identities) {
        bool sensitive;
        return RedactLine(line, IdentityRules(identities), out sensitive);
    }
    static string Normalize(string line, out bool escapedQuotes) {
        escapedQuotes = false;
        // Decode common log encodings before matching so encoded paths, JSON
        // fields and email addresses do not bypass the same rules.
        for (int i = 0; i < 2; ++i) {
            line = Uri.UnescapeDataString(line);
            line = UnicodeEscape.Replace(line, delegate(Match m) {
                return ((char)Convert.ToInt32(m.Groups[1].Value, 16)).ToString();
            });
            // Escaped quotes make a physical value boundary ambiguous, even
            // when the apparent closing quote is at the end of this line.
            escapedQuotes |= line.Contains("\\\"") || line.Contains("\\'");
            line = line.Replace("\\\"", "\"").Replace("\\/", "/");
        }
        return line;
    }
    static string RedactLine(string line, Regex[] identities, out bool hasSensitiveField) {
        bool escapedQuotes;
        line = Normalize(line, out escapedQuotes);
        if (PrivateKey.IsMatch(line) || BareScheme.IsMatch(line))
            throw new InvalidDataException("Sensitive multiline content");
        Match firstField = Fields.Match(line);
        hasSensitiveField = firstField.Success;
        if (hasSensitiveField && escapedQuotes)
            throw new InvalidDataException("Ambiguous escaped credential field");
        for (Match sensitive = firstField; sensitive.Success; sensitive = sensitive.NextMatch()) {
            string value = line.Substring(sensitive.Index + sensitive.Length).Trim();
            // A physical continuation could otherwise be exported as a new,
            // unlabeled line. Omit the file when the boundary is ambiguous.
            if (value.Length == 0 || value.EndsWith("\\") ||
                ((value[0] == '\"' || value[0] == '\'') && value.IndexOf(value[0], 1) < 0) ||
                (value[0] == '[' && value.IndexOf(']') < 0) ||
                (value[0] == '{' && value.IndexOf('}') < 0))
                throw new InvalidDataException("Multiline sensitive field");
            if (value[0] == '\"' || value[0] == '\'') {
                int closing = value.IndexOf(value[0], 1);
                string tail = value.Substring(closing + 1).TrimStart();
                if (tail.Length != 0 && tail[0] != ',' && tail[0] != '}' && tail[0] != ']')
                    throw new InvalidDataException("Ambiguous quoted field");
            }
        }
        if (hasSensitiveField) line = line.Substring(0, firstField.Index) + "<filtered>";
        foreach (Regex rule in Rules) line = rule.Replace(line, "<filtered>");
        // Match structural keys/addresses first. A local username such as
        // 'user' must not hide a field name or break email matching.
        foreach (Regex identity in identities) line = identity.Replace(line, "<identity>");
        return line;
    }
    static readonly Regex Timestamp = new Regex(@"^(?:\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}|\d{4}-\d{2}-\d{2}[T ]\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})?)");
    static string RedactRecord(string line, Regex[] identities, out bool sensitive) {
        Match stamp = Timestamp.Match(line);
        return stamp.Value + RedactLine(line.Substring(stamp.Length), identities, out sensitive);
    }
    public static void File(string source, string destination, string[] identities) {
        using (var input = new StreamReader(source, new UTF8Encoding(false, true), false))
        using (var output = new StreamWriter(destination, false, new UTF8Encoding(false))) {
            var line = new StringBuilder();
            Regex[] identityRules = IdentityRules(identities);
            bool sensitivePreviousLine = false;
            int c;
            while ((c = input.Read()) != -1) {
                if (c == '\n') {
                    string text = line.ToString();
                    if (sensitivePreviousLine && (text.Length == 0 || Char.IsWhiteSpace(text[0])))
                        throw new InvalidDataException("Folded sensitive field");
                    output.WriteLine(RedactRecord(text, identityRules, out sensitivePreviousLine));
                    line.Length = 0;
                } else {
                    if ((c < 32 && c != '\r' && c != '\t') || c == 127 || line.Length >= 65536)
                        throw new InvalidDataException("Unsupported log text");
                    line.Append((char)c);
                }
            }
            if (line.Length != 0) {
                if (sensitivePreviousLine && Char.IsWhiteSpace(line[0]))
                    throw new InvalidDataException("Folded sensitive field");
                output.WriteLine(RedactRecord(line.ToString(), identityRules, out sensitivePreviousLine));
            }
        }
    }
}
'@
    }
    [void][IO.Directory]::CreateDirectory($Destination)
    $identities = [string[]]@($env:USERNAME, $env:COMPUTERNAME, $env:USERDOMAIN,
        [Environment]::UserName, [Environment]::MachineName)
    $count = 0
    $omitted = 0
    $failed = 0
    foreach ($file in Get-ChildItem -LiteralPath $Source -Recurse -File -Force | Sort-Object FullName) {
        # Rebuild collection reports: they can contain arbitrary filenames and
        # exception messages. Raw logcat and unknown/binary formats stay local.
        if ($file.Name -in @('collection.txt', 'collection.tsv', 'root-security.txt') -or
            $file.Name -notmatch '\.(log|txt|tsv)(\.\d+)?$') { $omitted++; continue }
        $count++
        # No source filename or directory becomes a ZIP entry name.
        $target = Join-Path $Destination ('log-{0:D4}.txt' -f $count)
        try { [GesherDiagnosticsFilter]::File($file.FullName, $target, $identities) }
        catch {
            if ([IO.File]::Exists($target)) { Remove-Item -LiteralPath $target -Force -ErrorAction Stop }
            $failed++
        }
    }
    $summary = @(
        'Filtered diagnostics. Review before sharing: free-form application text may contain personal information.',
        'Known credentials, local identities, paths, URLs, contacts and device/network identifiers are filtered.',
        'Original filenames, raw logcat, unknown formats and original collection reports are omitted.',
        'Full diagnostics remain available separately for private troubleshooting.',
        "Collected UTC: $([DateTime]::UtcNow.ToString('o'))",
        "Collection complete: $CollectionComplete",
        "Text files included: $($count - $failed)", "Files omitted by format/report policy: $omitted",
        "Files omitted after filtering failure: $failed")
    [IO.File]::WriteAllLines((Join-Path $Destination 'collection.txt'), [string[]]$summary, [Text.UTF8Encoding]::new($false))
    return $failed -eq 0
}
