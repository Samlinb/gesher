# Contactables name search

These helpers supply the name-index behavior of Android 16's
`ContactsContract.CommonDataKinds.Contactables.CONTENT_FILTER_URI`.
They are isolated from Gesher's existing Contacts and Callables queries.

The source reference is AOSP `platform/packages/providers/ContactsProvider`,
tag `android-16.0.0_r4`:

| File | Upstream Git blob |
| --- | --- |
| [NameSplitter.java](https://github.com/msft-mirror-aosp/platform.packages.providers.ContactsProvider/blob/android-16.0.0_r4/src/com/android/providers/contacts/NameSplitter.java) | `ddd294f18ee34c76b589c55271ca71643b85bf29` |
| [NameLookupBuilder.java](https://github.com/msft-mirror-aosp/platform.packages.providers.ContactsProvider/blob/android-16.0.0_r4/src/com/android/providers/contacts/NameLookupBuilder.java) | `85da56ee4b1b468d4d51a06f865a0f0f365ec247` |
| [ContactLocaleUtils.java](https://github.com/msft-mirror-aosp/platform.packages.providers.ContactsProvider/blob/android-16.0.0_r4/src/com/android/providers/contacts/ContactLocaleUtils.java) | `a3e97779e901d3a73576d3a4b631870cbcee59ca` |
| [LocaleSet.java](https://github.com/msft-mirror-aosp/platform.packages.providers.ContactsProvider/blob/android-16.0.0_r4/src/com/android/providers/contacts/LocaleSet.java) | `ee0803368c96df23469a2cdefa25fbc932c3a997` |
| [HanziToPinyin.java](https://github.com/msft-mirror-aosp/platform.packages.providers.ContactsProvider/blob/android-16.0.0_r4/src/com/android/providers/contacts/HanziToPinyin.java) | `175d76674a916a4f4b329aa42017301e01139f08` |

The package is relocated and test annotations are removed. `NameLookupBuilder`
retains only the paths used to populate the search index; its database lookup
and aggregation paths are not used. A fixed `LocaleSet` and a corresponding
`ContactLocaleUtils` instance keep one rebuild and query in the same locale.

`ContactablesNameTokens` incorporates the relevant operations from
[SearchIndexManager](https://github.com/msft-mirror-aosp/platform.packages.providers.ContactsProvider/blob/android-16.0.0_r4/src/com/android/providers/contacts/SearchIndexManager.java),
[NameNormalizer](https://github.com/msft-mirror-aosp/platform.packages.providers.ContactsProvider/blob/android-16.0.0_r4/src/com/android/providers/contacts/NameNormalizer.java),
`Hex`, `CappedStringBuilder`, and the StructuredName, Nickname and Organization
data-row handlers. It uses Android ICU directly, the implementation behind
Android's `java.text` collator, with primary strength and canonical decomposition.
The FTS tokenizer, normalized hexadecimal tokens, token-prefix AND query,
10 KiB name-column cap, organization title/company, phonetic components and
locale-specific shorthand keys follow those upstream paths. Missing derived
display-name/style values in older Gesher rows are computed for the index without
rewriting the stored data.

`ContactablesNameIndex`, in the parent package, stores this derived name column in
FTS4. Schema version 2 adds the index, its locale metadata, and dirty-contact
triggers. Mutations and rollback affect dirty IDs in the source transaction;
deleting an aggregate removes its index entry immediately. Before the first
filtered Contactables query, the provider lock protects building the index.
After that, source mutations refresh it before committing, including an outer
batch commit, so lazy SQLite cursor execution/refill reads consistent source
rows and name tokens. A new database, a version-1 upgrade, or a locale change
rebuilds from the real source rows. An unchanged index uses a read-only fast
path. Ordinary Contacts and Callables searches keep their existing query paths.

The Windows/ART `ContactsProviderContractTest` covers the public provider routes,
name kinds, token/diacritic matching, Japanese/Korean/Chinese lookup behavior,
locale changes, mutation and batch rollback, version-1 upgrade, and existing
READ_CONTACTS/AppOps/URI-grant admission.
