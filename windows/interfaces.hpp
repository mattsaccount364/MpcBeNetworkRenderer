#pragma once
#include <unknwn.h>
#include <windows.h>
inline constexpr GUID CLSID_NetworkAudioRenderer{
    0x3a260af5, 0x04e6, 0x4b41, {0x99, 0x07, 0x20, 0x2e, 0x8f, 0xc6, 0x1a, 0xc5}};
inline constexpr GUID CLSID_NetworkAudioPage{
    0x70b1b392, 0x55b4, 0x4b3b, {0xa8, 0x17, 0x8d, 0x53, 0xea, 0x68, 0x11, 0x1f}};
struct __declspec(uuid("ad013f67-fdf7-4f8e-a439-90e27bd52d9c")) INetworkAudioConfig : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetEndpoint(LPCWSTR host, UINT port, BOOL verification) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetEndpoint(LPWSTR host,
                                                  UINT chars,
                                                  UINT *port,
                                                  BOOL *verification) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStatus(LPWSTR text, UINT chars) = 0;
};
