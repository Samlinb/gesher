// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0

// Gesher (devices track): the Windows.ApplicationModel.DataTransfer and
// Windows.Storage ABI used by share_win.cc and its host checks. Each vtable
// is declared up to the last method Gesher calls, in the order of the
// Windows SDK's windows.applicationmodel.datatransfer.idl /
// windows.storage.idl; the parameterized interface IDs are the SDK's.
#pragma once

#include <windows.h>
#include <stdint.h>

#include "winrt.h"

namespace gesher::devices::share::abi {

using winrt::HSTRING;
using winrt::IInspectable;

typedef unsigned char boolean_t;  // the ABI's boolean
struct EventRegistrationToken {
  int64_t value;
};

// {3A3DCD6C-3EAB-43DC-BCDE-45671CE800C8} (shobjidl_core.h)
struct IDataTransferManagerInterop : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetForWindow(HWND appWindow, REFIID riid, void** manager) = 0;
  virtual HRESULT STDMETHODCALLTYPE ShowShareUIForWindow(HWND appWindow) = 0;
};

struct IDataTransferManager : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE add_DataRequested(IUnknown* handler,
                                                      EventRegistrationToken* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_DataRequested(EventRegistrationToken token) = 0;
};

struct IDataTransferManagerStatics2 : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE IsSupported(boolean_t* result) = 0;
};

struct IRandomAccessStreamReference;

struct IDataPackagePropertySet : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Title(HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_Title(HSTRING value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Description(HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_Description(HSTRING value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Thumbnail(IRandomAccessStreamReference** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_Thumbnail(IRandomAccessStreamReference* value) = 0;
};

struct IDataPackage : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE GetView(IInspectable** view) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Properties(IDataPackagePropertySet** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_RequestedOperation(int* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_RequestedOperation(int value) = 0;
  virtual HRESULT STDMETHODCALLTYPE add_OperationCompleted(IUnknown* handler,
                                                           EventRegistrationToken* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_OperationCompleted(EventRegistrationToken token) = 0;
  virtual HRESULT STDMETHODCALLTYPE add_Destroyed(IUnknown* handler,
                                                  EventRegistrationToken* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_Destroyed(EventRegistrationToken token) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetData(HSTRING format, IInspectable* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetDataProvider(HSTRING format, IUnknown* provider) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetText(HSTRING value) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetUri(IUnknown* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetHtmlFormat(HSTRING value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_ResourceMap(IUnknown** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetRtf(HSTRING value) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetBitmap(IUnknown* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetStorageItemsReadOnly(IUnknown* items) = 0;
  virtual HRESULT STDMETHODCALLTYPE SetStorageItems(IUnknown* items, boolean_t readOnly) = 0;
};

struct IDataPackage3 : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE add_ShareCompleted(IUnknown* handler,
                                                       EventRegistrationToken* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_ShareCompleted(EventRegistrationToken token) = 0;
};

struct IDataPackage4 : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE add_ShareCanceled(IUnknown* handler,
                                                      EventRegistrationToken* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_ShareCanceled(EventRegistrationToken token) = 0;
};

struct IDataRequest : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Data(IInspectable** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_Data(IInspectable* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Deadline(int64_t* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE FailWithDisplayText(HSTRING value) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetDeferral(IInspectable** deferral) = 0;
};

struct IDataRequestedEventArgs : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Request(IDataRequest** value) = 0;
};

struct IHtmlFormatHelperStatics : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE GetStaticFragment(HSTRING format, HSTRING* fragment) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateHtmlFormat(HSTRING fragment, HSTRING* format) = 0;
};

struct IDataPackageView : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Properties(IInspectable** value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_RequestedOperation(int* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE ReportOperationCompleted(int value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_AvailableFormats(IInspectable** formats) = 0;
  virtual HRESULT STDMETHODCALLTYPE Contains(HSTRING format, boolean_t* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetDataAsync(HSTRING format, IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetTextAsync(IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetCustomTextAsync(HSTRING format, IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetUriAsync(IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetHtmlFormatAsync(IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetResourceMapAsync(IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetRtfAsync(IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetBitmapAsync(IInspectable** operation) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetStorageItemsAsync(IInspectable** operation) = 0;
};

struct IDataPackagePropertySetView : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Title(HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Description(HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Thumbnail(IRandomAccessStreamReference** value) = 0;
};

// Windows.Storage.Streams (windows.storage.streams.idl).
struct IRandomAccessStreamReference : IInspectable {
  // IAsyncOperation<IRandomAccessStreamWithContentType>
  virtual HRESULT STDMETHODCALLTYPE OpenReadAsync(IInspectable** operation) = 0;
};

struct IRandomAccessStreamReferenceStatics : IInspectable {
  // `file` is an IStorageFile.
  virtual HRESULT STDMETHODCALLTYPE CreateFromFile(IInspectable* file,
                                                   IRandomAccessStreamReference** reference) = 0;
};

struct IRandomAccessStream : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Size(UINT64* value) = 0;
};

struct IStorageFileStatics : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE GetFileFromPathAsync(HSTRING path, IInspectable** operation) = 0;
};

struct IStorageItem : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE RenameAsyncOverloadDefaultOptions(HSTRING name, IInspectable** op) = 0;
  virtual HRESULT STDMETHODCALLTYPE RenameAsync(HSTRING name, int option, IInspectable** op) = 0;
  virtual HRESULT STDMETHODCALLTYPE DeleteAsyncOverloadDefaultOptions(IInspectable** op) = 0;
  virtual HRESULT STDMETHODCALLTYPE DeleteAsync(int option, IInspectable** op) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetBasicPropertiesAsync(IInspectable** op) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Name(HSTRING* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Path(HSTRING* value) = 0;
};

template <typename T>
struct IIterator : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Current(T* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean_t* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE MoveNext(boolean_t* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE GetMany(UINT32 capacity, T* items, UINT32* count) = 0;
};

template <typename T>
struct IIterable : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE First(IIterator<T>** value) = 0;
};

template <typename T>
struct IVectorView : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE GetAt(UINT32 index, T* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Size(UINT32* value) = 0;
};

// Delegates are IUnknown-based: TypedEventHandler<TSender, TArgs>::Invoke.
struct ITypedEventHandler : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE Invoke(IInspectable* sender, IInspectable* args) = 0;
};

inline constexpr IID IID_IInspectable = {
    0xaf86e2e0, 0xb12d, 0x4c6a, {0x9c, 0x5a, 0xd7, 0xaa, 0x65, 0x10, 0x1e, 0x90}};
inline constexpr IID IID_IDataTransferManagerInterop = {
    0x3a3dcd6c, 0x3eab, 0x43dc, {0xbc, 0xde, 0x45, 0x67, 0x1c, 0xe8, 0x00, 0xc8}};
inline constexpr IID IID_IDataTransferManager = {
    0xa5caee9b, 0x8708, 0x49d1, {0x8d, 0x36, 0x67, 0xd2, 0x5a, 0x8d, 0xa0, 0x0c}};
inline constexpr IID IID_IDataTransferManagerStatics2 = {
    0xc54ec2ec, 0x9f97, 0x4d63, {0x98, 0x68, 0x39, 0x5e, 0x27, 0x1a, 0xd8, 0xf5}};
inline constexpr IID IID_IDataPackage = {
    0x61ebf5c7, 0xefea, 0x4346, {0x95, 0x54, 0x98, 0x1d, 0x7e, 0x19, 0x8f, 0xfe}};
inline constexpr IID IID_IDataPackage3 = {
    0x88f31f5d, 0x787b, 0x4d32, {0x96, 0x5a, 0xa9, 0x83, 0x81, 0x05, 0xa0, 0x56}};
inline constexpr IID IID_IDataPackage4 = {
    0x13a24ec8, 0x9382, 0x536f, {0x85, 0x2a, 0x30, 0x45, 0xe1, 0xb2, 0x9a, 0x3b}};
inline constexpr IID IID_IDataRequest = {
    0x4341ae3b, 0xfc12, 0x4e53, {0x8c, 0x02, 0xac, 0x71, 0x4c, 0x41, 0x5a, 0x27}};
inline constexpr IID IID_IDataRequestedEventArgs = {
    0xcb8ba807, 0x6ac5, 0x43c9, {0x8a, 0xc5, 0x9b, 0xa2, 0x32, 0x16, 0x31, 0x82}};
inline constexpr IID IID_IHtmlFormatHelperStatics = {
    0xe22e7749, 0xdd70, 0x446f, {0xae, 0xfc, 0x61, 0xce, 0xe5, 0x9f, 0x65, 0x5e}};
inline constexpr IID IID_IDataPackageView = {
    0x7b840471, 0x5900, 0x4d85, {0xa9, 0x0b, 0x10, 0xcb, 0x85, 0xfe, 0x35, 0x52}};
inline constexpr IID IID_IDataPackagePropertySetView = {
    0xb94cec01, 0x0c1a, 0x4c57, {0xbe, 0x55, 0x75, 0xd0, 0x12, 0x89, 0x73, 0x5d}};
inline constexpr IID IID_IStorageFileStatics = {
    0x5984c710, 0xdaf2, 0x43c8, {0x8b, 0xb4, 0xa4, 0xd3, 0xea, 0xcf, 0xd0, 0x3f}};
// Windows.Storage.IStorageFile.
inline constexpr IID IID_IStorageFile = {
    0xfa3f6186, 0x4214, 0x428c, {0xa6, 0x4c, 0x14, 0xc9, 0xac, 0x73, 0x15, 0xea}};
inline constexpr IID IID_IRandomAccessStreamReference = {
    0x33ee3134, 0x1dd6, 0x4e3a, {0x80, 0x67, 0xd1, 0xc1, 0x62, 0xe8, 0x64, 0x2b}};
inline constexpr IID IID_IRandomAccessStreamReferenceStatics = {
    0x857309dc, 0x3fbf, 0x4e7d, {0x98, 0x6f, 0xef, 0x3b, 0x1a, 0x07, 0xa9, 0x64}};
inline constexpr IID IID_IRandomAccessStream = {
    0x905a0fe1, 0xbc53, 0x11df, {0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda}};
// IAsyncOperation<IRandomAccessStreamWithContentType>.
inline constexpr IID IID_IAsyncOperation_IRandomAccessStreamWithContentType = {
    0xc4a57c5e, 0x32b0, 0x55b3, {0xad, 0x13, 0xce, 0x1c, 0x23, 0x04, 0x1e, 0xd6}};
inline constexpr IID IID_IStorageItem = {
    0x4207a996, 0xca2f, 0x42f7, {0xbd, 0xe8, 0x8b, 0x10, 0x45, 0x7a, 0x7f, 0x30}};
// IIterable<IStorageItem>, IIterator<IStorageItem>, IVectorView<IStorageItem>.
inline constexpr IID IID_IIterable_IStorageItem = {
    0xbb8b8418, 0x65d1, 0x544b, {0xb0, 0x83, 0x6d, 0x17, 0x2f, 0x56, 0x8c, 0x73}};
inline constexpr IID IID_IIterator_IStorageItem = {
    0x05b487c2, 0x3830, 0x5d3c, {0x98, 0xda, 0x25, 0xfa, 0x11, 0x54, 0x2d, 0xbd}};
inline constexpr IID IID_IVectorView_IStorageItem = {
    0x85575a41, 0x06cb, 0x58d0, {0xb9, 0x8a, 0x7c, 0x8f, 0x06, 0xe6, 0xe9, 0xd7}};
// TypedEventHandler<DataTransferManager, DataRequestedEventArgs>.
inline constexpr IID IID_DataRequestedHandler = {
    0xec6f9cc8, 0x46d0, 0x5e0e, {0xb4, 0xd2, 0x7d, 0x77, 0x73, 0xae, 0x37, 0xa0}};
// TypedEventHandler<DataPackage, IInspectable> (Destroyed, ShareCanceled).
inline constexpr IID IID_DataPackageHandler = {
    0xc156b0c3, 0x1cbc, 0x5ca4, {0x90, 0x1c, 0x62, 0xc5, 0xa8, 0xca, 0x5c, 0xb5}};
// TypedEventHandler<DataPackage, ShareCompletedEventArgs>.
inline constexpr IID IID_ShareCompletedHandler = {
    0xf8f7e24a, 0x56fe, 0x58df, {0xbc, 0x15, 0x23, 0x65, 0xae, 0xc0, 0x39, 0x66}};
// IAsyncOperation<HSTRING>, IAsyncOperation<IVectorView<IStorageItem>>.
inline constexpr IID IID_IAsyncOperation_HSTRING = {
    0x3e1fe603, 0xf897, 0x5263, {0xb3, 0x28, 0x08, 0x06, 0x42, 0x6b, 0x8a, 0x79}};
inline constexpr IID IID_IAsyncOperation_IVectorView_IStorageItem = {
    0x4b1c0fd7, 0x7a01, 0x5e7a, {0xa6, 0xfe, 0xbe, 0x45, 0x00, 0x28, 0x3f, 0x23}};
// IAsyncOperation<StorageFile>.
inline constexpr IID IID_IAsyncOperation_StorageFile = {
    0x5e52f8ce, 0xaced, 0x5a42, {0x95, 0xb4, 0xf6, 0x74, 0xdd, 0x84, 0x88, 0x5e}};
// IAgileObject {94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90}.
inline constexpr IID IID_IAgileObject = {
    0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

}  // namespace gesher::devices::share::abi
