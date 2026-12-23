#pragma once
#include <dshow.h>
#include <windows.h>
HRESULT exercise_graph(
    IBaseFilter *, LPCWSTR host, UINT port, UINT recovery_port = 0, bool intent_test = false);
bool exercise_clocks();
