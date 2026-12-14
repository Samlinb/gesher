/* Gesher: Windows toasts for the notification service (devsvc track); see
 * devsvc_toast.h. WinRT is reached through combase's functions, looked up when
 * first used; no WinRT library is linked. */

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>

#include <initguid.h> /* the interface ids of the headers below, defined here */
#include <inspectable.h>
#include <winstring.h>
#include <windows.data.xml.dom.h>
#include <windows.ui.notifications.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "devsvc_toast.h"

typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotification IToast;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotification2 IToast2;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotification4 IToast4;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationFactory IToastFactory;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics IToastStatics;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics2 IToastStatics2;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationHistory IToastHistory;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotificationHistory2 IToastHistory2;
typedef __FIVectorView_1_Windows__CUI__CNotifications__CToastNotification IToastList;
typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlElement IXmlElement;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastNotifier IToastNotifier;
typedef __x_ABI_CWindows_CUI_CNotifications_CIToastActivatedEventArgs IToastActivatedArgs;
typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlDocument IXmlDoc;
typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlDocumentIO IXmlDocIO;
typedef __x_ABI_CWindows_CData_CXml_CDom_CIXmlNodeSerializer IXmlSerializer;
typedef __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_IInspectable
    ActivatedHandler;
typedef __FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_IInspectableVtbl
    ActivatedHandlerVtbl;

/* --- combase ---------------------------------------------------------------------- */

typedef HRESULT(WINAPI* GetFactoryFn)(HSTRING, REFIID, void**);
typedef HRESULT(WINAPI* ActivateFn)(HSTRING, IInspectable**);
typedef HRESULT(WINAPI* CreateStringFn)(PCNZWCH, UINT32, HSTRING*);
typedef HRESULT(WINAPI* DeleteStringFn)(HSTRING);
typedef PCWSTR(WINAPI* RawBufferFn)(HSTRING, UINT32*);

static GetFactoryFn g_get_factory;
static ActivateFn g_activate;
static CreateStringFn g_create_string;
static DeleteStringFn g_delete_string;
static RawBufferFn g_raw_buffer;
static INIT_ONCE g_rt_once = INIT_ONCE_STATIC_INIT;
/* Serialize this process's show/remove/query+remove operations. */
static SRWLOCK g_toast_operation_lock = SRWLOCK_INIT;

static BOOL CALLBACK LoadCombase(PINIT_ONCE once, void* param, void** context) {
  (void)once;
  (void)param;
  (void)context;
  HMODULE m = LoadLibraryW(L"combase.dll");
  if (m == NULL) return TRUE;
  g_get_factory = (GetFactoryFn)(void*)GetProcAddress(m, "RoGetActivationFactory");
  g_activate = (ActivateFn)(void*)GetProcAddress(m, "RoActivateInstance");
  g_create_string = (CreateStringFn)(void*)GetProcAddress(m, "WindowsCreateString");
  g_delete_string = (DeleteStringFn)(void*)GetProcAddress(m, "WindowsDeleteString");
  g_raw_buffer = (RawBufferFn)(void*)GetProcAddress(m, "WindowsGetStringRawBuffer");
  return TRUE;
}

static int RtOk(void) {
  InitOnceExecuteOnce(&g_rt_once, LoadCombase, NULL, NULL);
  return g_get_factory && g_activate && g_create_string && g_delete_string && g_raw_buffer;
}

static HSTRING Hs(const wchar_t* s) {
  HSTRING h = NULL;
  g_create_string(s, (UINT32)wcslen(s), &h);
  return h;
}

static HRESULT HsChecked(const wchar_t* s, HSTRING* out) {
  *out = NULL;
  return g_create_string(s, (UINT32)wcslen(s), out);
}

static void HsFree(HSTRING h) {
  if (h != NULL) g_delete_string(h);
}

/* A copy of `h` (NUL-terminated, malloc'd), which is deleted. */
static wchar_t* HsTake(HSTRING h) {
  UINT32 n = 0;
  PCWSTR p = h != NULL ? g_raw_buffer(h, &n) : NULL;
  wchar_t* out = (wchar_t*)malloc((n + 1) * sizeof(wchar_t));
  if (out != NULL) {
    if (n > 0) memcpy(out, p, n * sizeof(wchar_t));
    out[n] = L'\0';
  }
  HsFree(h);
  return out;
}

#define RELEASE(p)                                \
  do {                                            \
    if ((p) != NULL) {                            \
      IUnknown* u_ = (IUnknown*)(p);              \
      u_->lpVtbl->Release(u_);                    \
      (p) = NULL;                                 \
    }                                             \
  } while (0)

#define QUERY(p, iid, out) (((IUnknown*)(p))->lpVtbl->QueryInterface((IUnknown*)(p), &(iid), (void**)(out)))

/* --- the Activated handler -------------------------------------------------------- */

typedef struct {
  ActivatedHandler base; /* first: the interface pointer is the object's address */
  volatile LONG refs;
  wchar_t* app_id;
} OnActivated;

static HRESULT STDMETHODCALLTYPE ActivatedQuery(ActivatedHandler* self, REFIID iid, void** out) {
  if (out == NULL) return E_POINTER;
  /* IAgileObject has no methods of its own: the handler may be called on any
   * thread (WinRT's thread pool calls it). */
  if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IAgileObject) ||
      IsEqualIID(iid,
                 &IID___FITypedEventHandler_2_Windows__CUI__CNotifications__CToastNotification_IInspectable)) {
    *out = self;
    InterlockedIncrement(&((OnActivated*)self)->refs);
    return S_OK;
  }
  *out = NULL;
  return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE ActivatedAddRef(ActivatedHandler* self) {
  return (ULONG)InterlockedIncrement(&((OnActivated*)self)->refs);
}

static ULONG STDMETHODCALLTYPE ActivatedRelease(ActivatedHandler* self) {
  OnActivated* o = (OnActivated*)self;
  LONG n = InterlockedDecrement(&o->refs);
  if (n == 0) {
    free(o->app_id);
    free(o);
  }
  return (ULONG)n;
}

static HRESULT STDMETHODCALLTYPE ActivatedInvoke(ActivatedHandler* self, IToast* sender,
                                                 IInspectable* args) {
  wchar_t* tag = NULL;
  wchar_t* group = NULL;
  wchar_t* arguments = NULL;
  IToast2* t2 = NULL;
  IToastActivatedArgs* e = NULL;
  if (sender != NULL &&
      SUCCEEDED(QUERY(sender, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotification2, &t2))) {
    HSTRING h = NULL;
    if (SUCCEEDED(t2->lpVtbl->get_Tag(t2, &h))) tag = HsTake(h);
    h = NULL;
    if (SUCCEEDED(t2->lpVtbl->get_Group(t2, &h))) group = HsTake(h);
    RELEASE(t2);
  }
  if (args != NULL &&
      SUCCEEDED(QUERY(args, IID___x_ABI_CWindows_CUI_CNotifications_CIToastActivatedEventArgs,
                      &e))) {
    HSTRING h = NULL;
    if (SUCCEEDED(e->lpVtbl->get_Arguments(e, &h))) arguments = HsTake(h);
    RELEASE(e);
  }
  gesher_toast_activated(((OnActivated*)self)->app_id, tag ? tag : L"", group ? group : L"",
                         arguments ? arguments : L"");
  free(tag);
  free(group);
  free(arguments);
  return S_OK;
}

static ActivatedHandlerVtbl g_activated_vtbl = {ActivatedQuery, ActivatedAddRef,
                                                ActivatedRelease, ActivatedInvoke};

static ActivatedHandler* NewActivatedHandler(const wchar_t* app_id) {
  OnActivated* o = (OnActivated*)calloc(1, sizeof(OnActivated));
  if (o == NULL) return NULL;
  o->base.lpVtbl = &g_activated_vtbl;
  o->refs = 1;
  o->app_id = _wcsdup(app_id);
  return &o->base;
}

/* --- the toasts shown and not removed --------------------------------------------- */
/* Kept so that their Activated handlers stay registered and Hide can take them
 * down; keyed by app id, group and tag. */

typedef struct {
  wchar_t* key;
  IToast* toast;
} Kept;

static SRWLOCK g_kept_lock = SRWLOCK_INIT;
static Kept* g_kept;   /* guarded by g_kept_lock */
static size_t g_count; /* guarded by g_kept_lock */
static size_t g_capacity;

static wchar_t* Key(const wchar_t* app_id, const wchar_t* tag, const wchar_t* group) {
  size_t n = wcslen(app_id) + wcslen(tag) + wcslen(group) + 3;
  wchar_t* k = (wchar_t*)malloc(n * sizeof(wchar_t));
  if (k != NULL) {
    wcscpy(k, app_id);
    wcscat(k, L"\n");
    wcscat(k, group);
    wcscat(k, L"\n");
    wcscat(k, tag);
  }
  return k;
}

/* Keeps `toast` under `key` (taken); returns the toast it replaces, if any. */
static IToast* Keep(wchar_t* key, IToast* toast) {
  IToast* old = NULL;
  AcquireSRWLockExclusive(&g_kept_lock);
  for (size_t i = 0; i < g_count; i++) {
    if (wcscmp(g_kept[i].key, key) == 0) {
      old = g_kept[i].toast;
      g_kept[i].toast = toast;
      free(key);
      key = NULL;
      break;
    }
  }
  if (key != NULL) {
    if (g_count == g_capacity) {
      size_t capacity = g_capacity ? g_capacity * 2 : 16;
      Kept* grown = (Kept*)realloc(g_kept, capacity * sizeof(Kept));
      if (grown == NULL) {
        ReleaseSRWLockExclusive(&g_kept_lock);
        free(key);
        return toast; /* not kept: the caller releases it */
      }
      g_kept = grown;
      g_capacity = capacity;
    }
    g_kept[g_count].key = key;
    g_kept[g_count].toast = toast;
    g_count++;
  }
  ReleaseSRWLockExclusive(&g_kept_lock);
  return old;
}

/* Takes out the kept toasts whose key starts with `prefix` (all of them for an
 * app: "<app id>\n"; one: its whole key) into `out` (at most `max`). */
static size_t TakeKept(const wchar_t* prefix, int exact, IToast** out, size_t max) {
  size_t n = 0;
  size_t len = wcslen(prefix);
  AcquireSRWLockExclusive(&g_kept_lock);
  for (size_t i = 0; i < g_count && n < max;) {
    int match = exact ? wcscmp(g_kept[i].key, prefix) == 0
                      : wcsncmp(g_kept[i].key, prefix, len) == 0;
    if (match) {
      out[n++] = g_kept[i].toast;
      free(g_kept[i].key);
      g_kept[i] = g_kept[--g_count];
    } else {
      i++;
    }
  }
  ReleaseSRWLockExclusive(&g_kept_lock);
  return n;
}

/* --- the manager ------------------------------------------------------------------- */

static HRESULT Statics(IToastStatics** out) {
  HSTRING name = Hs(L"Windows.UI.Notifications.ToastNotificationManager");
  HRESULT hr = g_get_factory(
      name, &IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics,
      (void**)out);
  HsFree(name);
  return hr;
}

static HRESULT Notifier(const wchar_t* app_id, IToastNotifier** out) {
  IToastStatics* statics = NULL;
  HRESULT hr = Statics(&statics);
  if (FAILED(hr)) return hr;
  HSTRING id = NULL;
  hr = HsChecked(app_id, &id);
  if (SUCCEEDED(hr)) hr = statics->lpVtbl->CreateToastNotifierWithId(statics, id, out);
  HsFree(id);
  RELEASE(statics);
  return hr;
}

static HRESULT History(IToastHistory** out) {
  IToastStatics* statics = NULL;
  IToastStatics2* statics2 = NULL;
  HRESULT hr = Statics(&statics);
  if (FAILED(hr)) return hr;
  hr = QUERY(statics, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotificationManagerStatics2,
             &statics2);
  if (SUCCEEDED(hr)) hr = statics2->lpVtbl->get_History(statics2, out);
  RELEASE(statics2);
  RELEASE(statics);
  return hr;
}

/* Explicit CI diagnostics. They never change a toast result, identity, or lookup.
 * History can lag Show, so an empty immediate snapshot is not a failed assertion. */
static int TraceToastEnabled(void) {
  wchar_t value[2];
  return GetEnvironmentVariableW(L"GESHER_TRACE_TOAST_IDENTITY", value, 2) == 1 && value[0] == L'1';
}

static void TraceToastString(const char* name, const wchar_t* value, UINT32 length) {
  fprintf(stderr, " %sLength=%u %s=\"", name, (unsigned)length, name);
  UINT32 limit = length < 4096 ? length : 4096;
  for (UINT32 i = 0; i < limit; ++i) {
    unsigned ch = (unsigned)value[i];
    if (ch >= 32 && ch < 127 && ch != '\\' && ch != '"') fputc((int)ch, stderr);
    else fprintf(stderr, "\\u%04x", ch);
  }
  if (limit != length) fputs("[truncated]", stderr);
  fputc('"', stderr);
}

static void TraceToastHString(const char* name, HSTRING value) {
  UINT32 length = 0;
  const wchar_t* text = value == NULL ? L"" : g_raw_buffer(value, &length);
  TraceToastString(name, text, length);
}

static int StringEquals(HSTRING value, const wchar_t* expected);

static void TraceToastObject(const char* phase, IToast* toast, IToast2* toast2,
    const wchar_t* expected_tag, const wchar_t* expected_group) {
  HSTRING tag = NULL, group = NULL;
  HRESULT tag_hr = toast2 ? toast2->lpVtbl->get_Tag(toast2, &tag) : E_POINTER;
  HRESULT group_hr = toast2 ? toast2->lpVtbl->get_Group(toast2, &group) : E_POINTER;
  fprintf(stderr, "TOAST_IDENTITY phase=%s getTag=0x%08lx getGroup=0x%08lx",
      phase, (unsigned long)tag_hr, (unsigned long)group_hr);
  TraceToastString("expectedTag", expected_tag, (UINT32)wcslen(expected_tag));
  TraceToastString("expectedGroup", expected_group, (UINT32)wcslen(expected_group));
  TraceToastHString("actualTag", tag); TraceToastHString("actualGroup", group);
  int matches = SUCCEEDED(tag_hr) && SUCCEEDED(group_hr)
      && StringEquals(tag, expected_tag) && StringEquals(group, expected_group);
  fprintf(stderr, " matches=%d\n", matches);
  if (!matches && toast != NULL) {
    IXmlDoc* doc = NULL;
    IXmlSerializer* serializer = NULL;
    HSTRING xml = NULL;
    HRESULT hr = toast->lpVtbl->get_Content(toast, &doc);
    if (SUCCEEDED(hr) && doc == NULL) hr = E_UNEXPECTED;
    if (SUCCEEDED(hr)) hr = QUERY(doc, IID___x_ABI_CWindows_CData_CXml_CDom_CIXmlNodeSerializer, &serializer);
    if (SUCCEEDED(hr) && serializer == NULL) hr = E_UNEXPECTED;
    if (SUCCEEDED(hr)) hr = serializer->lpVtbl->GetXml(serializer, &xml);
    fprintf(stderr, "TOAST_IDENTITY phase=%s xml=0x%08lx", phase, (unsigned long)hr);
    TraceToastHString("actualXml", xml); fputc('\n', stderr);
    HsFree(xml); RELEASE(serializer); RELEASE(doc);
  }
  HsFree(tag); HsFree(group);
}

static void TraceToastHistory(const char* phase, const wchar_t* app_id,
    const wchar_t* expected_tag, const wchar_t* expected_group) {
  IToastHistory* history = NULL;
  IToastHistory2* history2 = NULL;
  IToastList* list = NULL;
  HSTRING id = NULL;
  HRESULT hr = History(&history);
  if (SUCCEEDED(hr) && history == NULL) hr = E_UNEXPECTED;
  if (SUCCEEDED(hr)) hr = QUERY(history, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotificationHistory2, &history2);
  if (SUCCEEDED(hr) && history2 == NULL) hr = E_UNEXPECTED;
  if (SUCCEEDED(hr)) hr = HsChecked(app_id, &id);
  if (SUCCEEDED(hr)) hr = history2->lpVtbl->GetHistoryWithId(history2, id, &list);
  if (SUCCEEDED(hr) && list == NULL) hr = E_UNEXPECTED;
  UINT32 count = 0;
  if (SUCCEEDED(hr)) hr = list->lpVtbl->get_Size(list, &count);
  fprintf(stderr, "TOAST_IDENTITY phase=%s history=0x%08lx count=%u", phase,
      (unsigned long)hr, (unsigned)count);
  TraceToastString("appId", app_id, (UINT32)wcslen(app_id)); fputc('\n', stderr);
  for (UINT32 at = 0; SUCCEEDED(hr) && at < count && at < 16; ++at) {
    IToast* toast = NULL;
    IToast2* toast2 = NULL;
    HRESULT item_hr = list->lpVtbl->GetAt(list, at, &toast);
    if (SUCCEEDED(item_hr) && toast == NULL) item_hr = E_UNEXPECTED;
    if (SUCCEEDED(item_hr)) item_hr = QUERY(toast, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotification2, &toast2);
    fprintf(stderr, "TOAST_IDENTITY phase=%s index=%u item=0x%08lx\n", phase,
        (unsigned)at, (unsigned long)item_hr);
    if (SUCCEEDED(item_hr)) TraceToastObject(phase, toast, toast2, expected_tag, expected_group);
    RELEASE(toast2); RELEASE(toast);
  }
  if (count > 16) fprintf(stderr, "TOAST_IDENTITY phase=%s omitted=%u\n", phase, (unsigned)(count - 16));
  HsFree(id); RELEASE(list); RELEASE(history2); RELEASE(history);
  fflush(stderr);
}

static void Hide(const wchar_t* app_id, IToast* toast) {
  IToastNotifier* notifier = NULL;
  if (SUCCEEDED(Notifier(app_id, &notifier))) {
    notifier->lpVtbl->Hide(notifier, toast);
    RELEASE(notifier);
  }
}

static long ShowUnlocked(const wchar_t* app_id, const wchar_t* tag, const wchar_t* group,
                       const wchar_t* xml, int suppress_popup, int high) {
  if (!RtOk()) return E_NOTIMPL;
  IInspectable* doc_object = NULL;
  IXmlDocIO* io = NULL;
  IXmlDoc* doc = NULL;
  IToastFactory* factory = NULL;
  IToast* toast = NULL;
  IToast2* toast2 = NULL;
  IToast4* toast4 = NULL;
  IToastNotifier* notifier = NULL;
  HSTRING h = NULL;

  h = Hs(L"Windows.Data.Xml.Dom.XmlDocument");
  HRESULT hr = g_activate(h, &doc_object);
  HsFree(h);
  if (SUCCEEDED(hr)) {
    hr = QUERY(doc_object, IID___x_ABI_CWindows_CData_CXml_CDom_CIXmlDocumentIO, &io);
  }
  if (SUCCEEDED(hr)) {
    h = Hs(xml);
    hr = io->lpVtbl->LoadXml(io, h);
    HsFree(h);
  }
  if (SUCCEEDED(hr)) {
    hr = QUERY(doc_object, IID___x_ABI_CWindows_CData_CXml_CDom_CIXmlDocument, &doc);
  }
  if (SUCCEEDED(hr)) {
    h = Hs(L"Windows.UI.Notifications.ToastNotification");
    hr = g_get_factory(h, &IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotificationFactory,
                       (void**)&factory);
    HsFree(h);
  }
  if (SUCCEEDED(hr)) hr = factory->lpVtbl->CreateToastNotification(factory, doc, &toast);
  if (SUCCEEDED(hr)) {
    hr = QUERY(toast, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotification2, &toast2);
  }
  if (SUCCEEDED(hr)) {
    hr = HsChecked(tag, &h);
    if (SUCCEEDED(hr)) hr = toast2->lpVtbl->put_Tag(toast2, h);
    HsFree(h);
  }
  if (SUCCEEDED(hr)) {
    hr = HsChecked(group, &h);
    if (SUCCEEDED(hr)) hr = toast2->lpVtbl->put_Group(toast2, h);
    HsFree(h);
  }
  if (TraceToastEnabled()) {
    fprintf(stderr, "TOAST_IDENTITY phase=after-set result=0x%08lx\n", (unsigned long)hr);
    TraceToastObject("after-set", toast, toast2, tag, group);
  }
  if (SUCCEEDED(hr) && suppress_popup) toast2->lpVtbl->put_SuppressPopup(toast2, TRUE);
  if (SUCCEEDED(hr) && high &&
      SUCCEEDED(QUERY(toast, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotification4,
                      &toast4))) {
    toast4->lpVtbl->put_Priority(toast4,
                                 ToastNotificationPriority_High);
  }
  if (SUCCEEDED(hr)) {
    ActivatedHandler* handler = NewActivatedHandler(app_id);
    if (handler != NULL) {
      EventRegistrationToken token;
      toast->lpVtbl->add_Activated(toast, handler, &token);
      handler->lpVtbl->Release(handler);
    }
    hr = Notifier(app_id, &notifier);
  }
  if (SUCCEEDED(hr)) hr = notifier->lpVtbl->Show(notifier, toast);
  if (TraceToastEnabled()) {
    fprintf(stderr, "TOAST_IDENTITY phase=after-show result=0x%08lx\n", (unsigned long)hr);
    TraceToastObject("after-show", toast, toast2, tag, group);
    TraceToastHistory("after-show-history", app_id, tag, group);
  }
  if (SUCCEEDED(hr)) {
    IToast* old = Keep(Key(app_id, tag, group), toast);
    toast = NULL; /* kept */
    RELEASE(old);
  }
  RELEASE(notifier);
  RELEASE(toast4);
  RELEASE(toast2);
  RELEASE(toast);
  RELEASE(factory);
  RELEASE(doc);
  RELEASE(io);
  RELEASE(doc_object);
  return hr;
}

static long RemoveUnlocked(const wchar_t* app_id, const wchar_t* tag, const wchar_t* group) {
  if (!RtOk()) return E_NOTIMPL;
  HSTRING t = NULL, g = NULL, id = NULL;
  HRESULT hr = HsChecked(tag, &t);
  if (SUCCEEDED(hr)) hr = HsChecked(group, &g);
  if (SUCCEEDED(hr)) hr = HsChecked(app_id, &id);
  if (FAILED(hr)) {
    HsFree(t); HsFree(g); HsFree(id);
    return hr;
  }
  wchar_t* key = Key(app_id, tag, group);
  IToast* kept[1];
  size_t n = key != NULL ? TakeKept(key, 1, kept, 1) : 0;
  free(key);
  for (size_t i = 0; i < n; i++) {
    Hide(app_id, kept[i]); /* the popup, if it is still up */
    RELEASE(kept[i]);
  }
  IToastHistory* history = NULL;
  hr = History(&history);
  if (SUCCEEDED(hr)) {
    hr = history->lpVtbl->RemoveGroupedTagWithId(history, t, g, id);
  }
  if (TraceToastEnabled()) {
    fprintf(stderr, "TOAST_IDENTITY phase=after-remove result=0x%08lx\n", (unsigned long)hr);
    TraceToastHistory("after-remove-history", app_id, tag, group);
  }
  HsFree(t); HsFree(g); HsFree(id);
  RELEASE(history);
  return hr;
}

static long ClearUnlocked(const wchar_t* app_id) {
  if (!RtOk()) return E_NOTIMPL;
  size_t len = wcslen(app_id);
  wchar_t* prefix = (wchar_t*)malloc((len + 2) * sizeof(wchar_t));
  if (prefix == NULL) return E_OUTOFMEMORY;
  wcscpy(prefix, app_id);
  wcscat(prefix, L"\n");
  IToast* kept[64];
  size_t n;
  while ((n = TakeKept(prefix, 0, kept, 64)) > 0) {
    for (size_t i = 0; i < n; i++) {
      Hide(app_id, kept[i]);
      RELEASE(kept[i]);
    }
  }
  free(prefix);
  IToastHistory* history = NULL;
  HRESULT hr = History(&history);
  if (SUCCEEDED(hr)) {
    HSTRING id = NULL;
    hr = HsChecked(app_id, &id);
    if (SUCCEEDED(hr)) hr = history->lpVtbl->ClearWithId(history, id);
    HsFree(id);
  }
  RELEASE(history);
  return hr;
}

static int StringEquals(HSTRING value, const wchar_t* expected) {
  UINT32 length = 0;
  const wchar_t* chars = g_raw_buffer(value, &length);
  return wcslen(expected) == length && (length == 0 || !wmemcmp(chars, expected, length));
}

/* S_OK: absent, or matching owner's toast removed. S_FALSE: another owner;
 * failures and owner mismatches must never become an unconditional remove. */
static long RemoveHistoryChecked(IToastHistory* history, const wchar_t* app_id,
                                  const wchar_t* tag, const wchar_t* group,
                                  const wchar_t* launch,
                                  long (*remove_toast)(const wchar_t*, const wchar_t*, const wchar_t*)) {
  IToastHistory2* history2 = NULL;
  IToastList* list = NULL;
  HRESULT hr = QUERY(history, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotificationHistory2, &history2);
  if (SUCCEEDED(hr) && history2 == NULL) hr = E_UNEXPECTED;
  HSTRING id = Hs(app_id);
  if (SUCCEEDED(hr) && id == NULL) hr = E_OUTOFMEMORY;
  if (SUCCEEDED(hr)) hr = history2->lpVtbl->GetHistoryWithId(history2, id, &list);
  HsFree(id);
  UINT32 count = 0;
  if (SUCCEEDED(hr) && list == NULL) hr = E_UNEXPECTED;
  if (SUCCEEDED(hr)) hr = list->lpVtbl->get_Size(list, &count);
  int matches = 0;
  for (UINT32 at = 0; SUCCEEDED(hr) && at < count; ++at) {
    IToast* toast = NULL;
    IToast2* toast2 = NULL;
    IXmlDoc* content = NULL;
    IXmlElement* root = NULL;
    HSTRING actual_tag = NULL, actual_group = NULL, actual_launch = NULL, name = NULL;
    hr = list->lpVtbl->GetAt(list, at, &toast);
    if (SUCCEEDED(hr) && toast == NULL) hr = E_UNEXPECTED;
    if (SUCCEEDED(hr)) hr = QUERY(toast, IID___x_ABI_CWindows_CUI_CNotifications_CIToastNotification2, &toast2);
    if (SUCCEEDED(hr) && toast2 == NULL) hr = E_UNEXPECTED;
    if (SUCCEEDED(hr)) hr = toast2->lpVtbl->get_Tag(toast2, &actual_tag);
    if (SUCCEEDED(hr)) hr = toast2->lpVtbl->get_Group(toast2, &actual_group);
    int candidate = SUCCEEDED(hr) && StringEquals(actual_tag, tag) && StringEquals(actual_group, group);
    if (candidate) {
      hr = toast->lpVtbl->get_Content(toast, &content);
      if (SUCCEEDED(hr) && content == NULL) hr = E_UNEXPECTED;
      if (SUCCEEDED(hr)) hr = content->lpVtbl->get_DocumentElement(content, &root);
      if (SUCCEEDED(hr) && root == NULL) hr = E_UNEXPECTED;
      name = Hs(L"launch");
      if (SUCCEEDED(hr) && name == NULL) hr = E_OUTOFMEMORY;
      if (SUCCEEDED(hr)) hr = root->lpVtbl->GetAttribute(root, name, &actual_launch);
      if (SUCCEEDED(hr)) {
        matches = StringEquals(actual_launch, launch);
        if (!matches) hr = S_FALSE;
      }
    }
    HsFree(name); HsFree(actual_launch); HsFree(actual_group); HsFree(actual_tag);
    RELEASE(root); RELEASE(content); RELEASE(toast2); RELEASE(toast);
    if (candidate) break;
  }
  RELEASE(list); RELEASE(history2);
  if (hr == S_OK && matches) return remove_toast(app_id, tag, group);
  return hr;
}

long gesher_toast_show(const wchar_t* app_id, const wchar_t* tag, const wchar_t* group,
                       const wchar_t* xml, int suppress_popup, int high) {
  AcquireSRWLockExclusive(&g_toast_operation_lock);
  long hr = ShowUnlocked(app_id, tag, group, xml, suppress_popup, high);
  ReleaseSRWLockExclusive(&g_toast_operation_lock);
  return hr;
}

int gesher_toast_enabled(const wchar_t* app_id) {
  if (!app_id || !app_id[0] || !RtOk()) return 0;
  IToastNotifier* notifier = NULL;
  HRESULT hr = Notifier(app_id, &notifier);
  __x_ABI_CWindows_CUI_CNotifications_CNotificationSetting setting =
      NotificationSetting_DisabledForApplication;
  if (SUCCEEDED(hr) && notifier) hr = notifier->lpVtbl->get_Setting(notifier, &setting);
  else hr = E_FAIL;
  RELEASE(notifier);
  return SUCCEEDED(hr) && setting == NotificationSetting_Enabled;
}

long gesher_toast_remove(const wchar_t* app_id, const wchar_t* tag, const wchar_t* group) {
  AcquireSRWLockExclusive(&g_toast_operation_lock);
  long hr = RemoveUnlocked(app_id, tag, group);
  ReleaseSRWLockExclusive(&g_toast_operation_lock);
  return hr;
}

long gesher_toast_remove_if_launch(const wchar_t* app_id, const wchar_t* tag,
                                  const wchar_t* group, const wchar_t* launch) {
  if (!RtOk()) return E_NOTIMPL;
  AcquireSRWLockExclusive(&g_toast_operation_lock);
  IToastHistory* history = NULL;
  HRESULT hr = History(&history);
  if (SUCCEEDED(hr)) hr = RemoveHistoryChecked(history, app_id, tag, group, launch, RemoveUnlocked);
  RELEASE(history);
  ReleaseSRWLockExclusive(&g_toast_operation_lock);
  return hr;
}

long gesher_toast_clear(const wchar_t* app_id) {
  AcquireSRWLockExclusive(&g_toast_operation_lock);
  long hr = ClearUnlocked(app_id);
  ReleaseSRWLockExclusive(&g_toast_operation_lock);
  return hr;
}
