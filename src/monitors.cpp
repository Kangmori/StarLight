#include <windows.h>
#include <winioctl.h>
#include <ntddvdeo.h>
#include <physicalmonitorenumerationapi.h>
#include <lowlevelmonitorconfigurationapi.h>
#include <objbase.h>
#include <oleauto.h>
#include <wbemidl.h>
#include "monitors.h"

namespace {

// 未公开的 SDR 白电平写入类型
constexpr UINT32 kSetSdrWhiteLevelType = 0xFFFFFFEEu;

struct SetSdrWhite {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  UINT32 SDRWhiteLevel;
  BYTE finalValue;
};

struct AdvColorInfo2 {
  DISPLAYCONFIG_DEVICE_INFO_HEADER header;
  UINT32 value;
  UINT32 colorEncoding;
  UINT32 bitsPerColorChannel;
  UINT32 activeColorMode;
};

static IWbemServices* g_wmiSvc = nullptr;
static bool g_uiComInit = false;

static void* HAlloc(SIZE_T cb) {
  return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cb);
}

static void HFree(void* p) {
  if (p) {
    HeapFree(GetProcessHeap(), 0, p);
  }
}

static int Clamp(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static bool IsInternalTech(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY t) {
  return t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
         t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
         t == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED;
}

static void FormatName(WCHAR dst[64], const WCHAR* friendly, bool isInternal, int extIdx, bool isHdr) {
  const int maxLen = isHdr ? (64 - 6 - 1) : (64 - 1);
  if (friendly && friendly[0] != L'\0') {
    lstrcpynW(dst, friendly, maxLen + 1);
  } else if (isInternal) {
    lstrcpynW(dst, L"内置显示器", maxLen + 1);
  } else {
    WCHAR tmp[32];
    wsprintfW(tmp, L"显示器 %d", extIdx);
    lstrcpynW(dst, tmp, maxLen + 1);
  }
  if (isHdr) {
    int len = lstrlenW(dst);
    lstrcpynW(dst + len, L" · SDR", 64 - len);
  }
}

// ---------------- LCD IOCTL ----------------

static HANDLE OpenLcd() {
  return CreateFileW(L"\\\\.\\LCD",
                     GENERIC_READ | GENERIC_WRITE,
                     FILE_SHARE_READ | FILE_SHARE_WRITE,
                     nullptr,
                     OPEN_EXISTING,
                     0,
                     nullptr);
}

static bool LcdRead(int* outPct) {
  HANDLE h = OpenLcd();
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }

  BYTE levels[256];
  DWORD ret = 0;
  BOOL ok = DeviceIoControl(h, IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS,
                            nullptr, 0, levels, sizeof(levels), &ret, nullptr);
  if (!ok || ret == 0) {
    CloseHandle(h);
    return false;
  }

  DISPLAY_BRIGHTNESS db;
  ZeroMemory(&db, sizeof(db));
  ok = DeviceIoControl(h, IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS,
                       nullptr, 0, &db, sizeof(db), &ret, nullptr);
  CloseHandle(h);
  if (!ok) {
    return false;
  }

  SYSTEM_POWER_STATUS sps;
  ZeroMemory(&sps, sizeof(sps));
  GetSystemPowerStatus(&sps);
  int val = (sps.ACLineStatus == 1) ? static_cast<int>(db.ucACBrightness)
                                    : static_cast<int>(db.ucDCBrightness);
  *outPct = Clamp(val, 0, 100);
  return true;
}

static bool LcdWrite(int pct) {
  pct = Clamp(pct, 0, 100);
  HANDLE h = OpenLcd();
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }

  BYTE levels[256];
  DWORD ret = 0;
  BOOL ok = DeviceIoControl(h, IOCTL_VIDEO_QUERY_SUPPORTED_BRIGHTNESS,
                            nullptr, 0, levels, sizeof(levels), &ret, nullptr);
  if (!ok || ret == 0) {
    CloseHandle(h);
    return false;
  }

  BYTE best = levels[0];
  int bestDiff = static_cast<int>(best) - pct;
  if (bestDiff < 0) bestDiff = -bestDiff;
  for (DWORD i = 1; i < ret && i < sizeof(levels); ++i) {
    int diff = static_cast<int>(levels[i]) - pct;
    if (diff < 0) diff = -diff;
    if (diff < bestDiff) {
      bestDiff = diff;
      best = levels[i];
    }
  }

  DISPLAY_BRIGHTNESS db;
  db.ucDisplayPolicy = DISPLAYPOLICY_BOTH;
  db.ucACBrightness = best;
  db.ucDCBrightness = best;
  ok = DeviceIoControl(h, IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS,
                       &db, sizeof(db), nullptr, 0, &ret, nullptr);
  CloseHandle(h);
  return ok != FALSE;
}

// ---------------- WMI fallback ----------------

static void EnsureThreadCom(bool* flag) {
  if (!*flag) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
      *flag = true;
    }
  }
}

static bool WmiEnsure(bool* comFlag) {
  EnsureThreadCom(comFlag);
  if (g_wmiSvc) {
    return true;
  }

  IWbemLocator* loc = nullptr;
  HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IWbemLocator, reinterpret_cast<void**>(&loc));
  if (FAILED(hr) || !loc) {
    return false;
  }

  BSTR ns = SysAllocString(L"ROOT\\WMI");
  IWbemServices* svc = nullptr;
  if (ns) {
    hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc);
    SysFreeString(ns);
  } else {
    hr = E_OUTOFMEMORY;
  }
  loc->Release();
  if (FAILED(hr) || !svc) {
    return false;
  }

  hr = CoSetProxyBlanket(svc,
                         RPC_C_AUTHN_WINNT,
                         RPC_C_AUTHZ_NONE,
                         nullptr,
                         RPC_C_AUTHN_LEVEL_CALL,
                         RPC_C_IMP_LEVEL_IMPERSONATE,
                         nullptr,
                         EOAC_NONE);
  if (FAILED(hr)) {
    svc->Release();
    return false;
  }

  g_wmiSvc = svc;
  return true;
}

static bool WmiRead(int* outPct) {
  if (!WmiEnsure(&g_uiComInit)) {
    return false;
  }

  BSTR lang = SysAllocString(L"WQL");
  BSTR query = SysAllocString(L"SELECT CurrentBrightness FROM WmiMonitorBrightness");
  if (!lang || !query) {
    if (lang) SysFreeString(lang);
    if (query) SysFreeString(query);
    return false;
  }

  IEnumWbemClassObject* en = nullptr;
  HRESULT hr = g_wmiSvc->ExecQuery(lang, query,
                                   WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                   nullptr, &en);
  SysFreeString(lang);
  SysFreeString(query);
  if (FAILED(hr) || !en) {
    return false;
  }

  IWbemClassObject* obj = nullptr;
  ULONG got = 0;
  bool ok = false;
  if (SUCCEEDED(en->Next(WBEM_INFINITE, 1, &obj, &got)) && got == 1 && obj) {
    VARIANT vt;
    VariantInit(&vt);
    if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &vt, nullptr, nullptr))) {
      int val = 0;
      if (vt.vt == VT_UI1) {
        val = vt.bVal;
        ok = true;
      } else if (vt.vt == VT_I4) {
        val = vt.lVal;
        ok = true;
      } else if (vt.vt == VT_UI4) {
        val = static_cast<int>(vt.ulVal);
        ok = true;
      }
      if (ok) {
        *outPct = Clamp(val, 0, 100);
      }
    }
    VariantClear(&vt);
    obj->Release();
  }
  en->Release();
  return ok;
}

static bool WmiWrite(int pct, bool* comFlag) {
  pct = Clamp(pct, 0, 100);
  if (!WmiEnsure(comFlag)) {
    return false;
  }

  BSTR lang = SysAllocString(L"WQL");
  BSTR query = SysAllocString(L"SELECT __PATH FROM WmiMonitorBrightnessMethods");
  if (!lang || !query) {
    if (lang) SysFreeString(lang);
    if (query) SysFreeString(query);
    return false;
  }

  IEnumWbemClassObject* en = nullptr;
  HRESULT hr = g_wmiSvc->ExecQuery(lang, query,
                                   WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                   nullptr, &en);
  SysFreeString(lang);
  SysFreeString(query);
  if (FAILED(hr) || !en) {
    return false;
  }

  IWbemClassObject* inst = nullptr;
  ULONG got = 0;
  BSTR path = nullptr;
  if (SUCCEEDED(en->Next(WBEM_INFINITE, 1, &inst, &got)) && got == 1 && inst) {
    VARIANT vt;
    VariantInit(&vt);
    if (SUCCEEDED(inst->Get(L"__PATH", 0, &vt, nullptr, nullptr)) && vt.vt == VT_BSTR && vt.bstrVal) {
      path = SysAllocString(vt.bstrVal);
    }
    VariantClear(&vt);
    inst->Release();
  }
  en->Release();
  if (!path) {
    return false;
  }

  bool ok = false;
  BSTR clsName = SysAllocString(L"WmiMonitorBrightnessMethods");
  BSTR methodName = SysAllocString(L"WmiSetBrightness");
  IWbemClassObject* cls = nullptr;
  if (clsName && methodName &&
      SUCCEEDED(g_wmiSvc->GetObject(clsName, 0, nullptr, &cls, nullptr)) && cls) {
    IWbemClassObject* inDef = nullptr;
    if (SUCCEEDED(cls->GetMethod(methodName, 0, &inDef, nullptr)) && inDef) {
      IWbemClassObject* inParams = nullptr;
      if (SUCCEEDED(inDef->SpawnInstance(0, &inParams)) && inParams) {
        VARIANT vTimeout;
        VariantInit(&vTimeout);
        vTimeout.vt = VT_I4;
        vTimeout.lVal = 0;
        inParams->Put(L"Timeout", 0, &vTimeout, 0);

        VARIANT vBright;
        VariantInit(&vBright);
        vBright.vt = VT_UI1;
        vBright.bVal = static_cast<BYTE>(pct);
        inParams->Put(L"Brightness", 0, &vBright, 0);

        IWbemClassObject* outParams = nullptr;
        hr = g_wmiSvc->ExecMethod(path, methodName, 0, nullptr, inParams, &outParams, nullptr);
        if (outParams) {
          outParams->Release();
        }
        ok = SUCCEEDED(hr);
        inParams->Release();
      }
      inDef->Release();
    }
    cls->Release();
  }
  if (clsName) SysFreeString(clsName);
  if (methodName) SysFreeString(methodName);
  SysFreeString(path);
  return ok;
}

// ---------------- SDR White Level ----------------

static bool SdrRead(LUID adapter, UINT32 targetId, int* outPct) {
  DISPLAYCONFIG_SDR_WHITE_LEVEL sdr;
  ZeroMemory(&sdr, sizeof(sdr));
  sdr.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
  sdr.header.size = sizeof(sdr);
  sdr.header.adapterId = adapter;
  sdr.header.id = targetId;
  if (DisplayConfigGetDeviceInfo(&sdr.header) != ERROR_SUCCESS) {
    return false;
  }
  int pct = (static_cast<int>(sdr.SDRWhiteLevel) - 1000 + 25) / 50;
  *outPct = Clamp(pct, 0, 100);
  return true;
}

static bool SdrWrite(LUID adapter, UINT32 targetId, int pct) {
  pct = Clamp(pct, 0, 100);
  SetSdrWhite sdr;
  ZeroMemory(&sdr, sizeof(sdr));
  sdr.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(kSetSdrWhiteLevelType);
  sdr.header.size = sizeof(sdr);
  sdr.header.adapterId = adapter;
  sdr.header.id = targetId;
  sdr.SDRWhiteLevel = static_cast<UINT32>(1000 + 50 * pct);
  sdr.finalValue = 1;
  return DisplayConfigSetDeviceInfo(&sdr.header) == ERROR_SUCCESS;
}

// ---------------- DDC/CI ----------------

static bool DdcRead(HANDLE phys, int* outPct, DWORD* outMax) {
  DWORD cur = 0;
  DWORD max = 0;
  BOOL ok = GetVCPFeatureAndVCPFeatureReply(phys, 0x10, nullptr, &cur, &max);
  if (!ok) {
    ok = GetVCPFeatureAndVCPFeatureReply(phys, 0x10, nullptr, &cur, &max);
  }
  if (!ok || max == 0) {
    return false;
  }
  *outMax = max;
  *outPct = Clamp(static_cast<int>((static_cast<ULONGLONG>(cur) * 100u) / max), 0, 100);
  return true;
}

static bool DdcWrite(HANDLE phys, int pct, DWORD max) {
  if (max == 0) {
    return false;
  }
  pct = Clamp(pct, 0, 100);
  DWORD val = static_cast<DWORD>((static_cast<ULONGLONG>(pct) * max) / 100u);
  BOOL ok = SetVCPFeature(phys, 0x10, val);
  if (!ok) {
    ok = SetVCPFeature(phys, 0x10, val);
  }
  return ok != FALSE;
}

// ---------------- HMONITOR 映射 ----------------

struct MonEntry {
  WCHAR device[CCHDEVICENAME];
  HMONITOR hm;
  PHYSICAL_MONITOR* pms;
  BYTE* used;
  DWORD pmCount;
  DWORD nextIdx;
  bool fetched;
};

struct EnumCtx {
  MonEntry* list;
  int count;
  int cap;
};

static BOOL CALLBACK MonEnumProc(HMONITOR hm, HDC, LPRECT, LPARAM lp) {
  EnumCtx* ctx = reinterpret_cast<EnumCtx*>(lp);
  MONITORINFOEXW mi;
  ZeroMemory(&mi, sizeof(mi));
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(hm, &mi)) {
    return TRUE;
  }
  if (ctx->count >= ctx->cap) {
    int newCap = ctx->cap == 0 ? 8 : ctx->cap * 2;
    MonEntry* nl = static_cast<MonEntry*>(HAlloc(static_cast<SIZE_T>(newCap) * sizeof(MonEntry)));
    if (!nl) {
      return FALSE;
    }
    if (ctx->list && ctx->count > 0) {
      CopyMemory(nl, ctx->list, static_cast<SIZE_T>(ctx->count) * sizeof(MonEntry));
    }
    HFree(ctx->list);
    ctx->list = nl;
    ctx->cap = newCap;
  }
  MonEntry* e = &ctx->list[ctx->count++];
  lstrcpynW(e->device, mi.szDevice, CCHDEVICENAME);
  e->hm = hm;
  return TRUE;
}

static MonEntry* FindMonEntry(EnumCtx* ctx, const WCHAR* device) {
  for (int i = 0; i < ctx->count; ++i) {
    if (lstrcmpiW(ctx->list[i].device, device) == 0) {
      return &ctx->list[i];
    }
  }
  return nullptr;
}

static void EnsurePhysicals(MonEntry* e) {
  if (e->fetched) {
    return;
  }
  e->fetched = true;
  DWORD n = 0;
  if (!GetNumberOfPhysicalMonitorsFromHMONITOR(e->hm, &n) || n == 0) {
    return;
  }
  PHYSICAL_MONITOR* pms = static_cast<PHYSICAL_MONITOR*>(HAlloc(static_cast<SIZE_T>(n) * sizeof(PHYSICAL_MONITOR)));
  BYTE* used = static_cast<BYTE*>(HAlloc(n));
  if (!pms || !used) {
    HFree(pms);
    HFree(used);
    return;
  }
  if (!GetPhysicalMonitorsFromHMONITOR(e->hm, n, pms)) {
    HFree(pms);
    HFree(used);
    return;
  }
  e->pms = pms;
  e->used = used;
  e->pmCount = n;
}

static void FreeEnumCtx(EnumCtx* ctx) {
  for (int i = 0; i < ctx->count; ++i) {
    MonEntry* e = &ctx->list[i];
    if (e->pms) {
      for (DWORD j = 0; j < e->pmCount; ++j) {
        if (!e->used || !e->used[j]) {
          DestroyPhysicalMonitor(e->pms[j].hPhysicalMonitor);
        }
      }
      HFree(e->pms);
      HFree(e->used);
    }
  }
  HFree(ctx->list);
  ctx->list = nullptr;
  ctx->count = 0;
  ctx->cap = 0;
}

}  // namespace

bool BuildList(MonList* out) {
  out->items = nullptr;
  out->count = 0;

  UINT32 pathCount = 0;
  UINT32 modeCount = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS) {
    return false;
  }
  if (pathCount == 0) {
    return true;
  }

  DISPLAYCONFIG_PATH_INFO* paths = static_cast<DISPLAYCONFIG_PATH_INFO*>(
      HAlloc(static_cast<SIZE_T>(pathCount) * sizeof(DISPLAYCONFIG_PATH_INFO)));
  DISPLAYCONFIG_MODE_INFO* modes = static_cast<DISPLAYCONFIG_MODE_INFO*>(
      HAlloc(static_cast<SIZE_T>(modeCount) * sizeof(DISPLAYCONFIG_MODE_INFO)));
  Mon* items = static_cast<Mon*>(HAlloc(static_cast<SIZE_T>(pathCount) * sizeof(Mon)));
  if (!paths || !modes || !items) {
    HFree(paths);
    HFree(modes);
    HFree(items);
    return false;
  }

  LONG qrc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths, &modeCount, modes, nullptr);
  HFree(modes);
  modes = nullptr;
  if (qrc != ERROR_SUCCESS) {
    HFree(paths);
    HFree(items);
    return false;
  }

  EnumCtx enumCtx;
  ZeroMemory(&enumCtx, sizeof(enumCtx));
  EnumDisplayMonitors(nullptr, nullptr, MonEnumProc, reinterpret_cast<LPARAM>(&enumCtx));

  int extIdx = 0;
  for (UINT32 i = 0; i < pathCount; ++i) {
    const DISPLAYCONFIG_PATH_INFO& p = paths[i];
    Mon* m = &items[i];
    m->adapter = p.targetInfo.adapterId;
    m->targetId = p.targetInfo.id;
    m->kind = K_NONE;

    DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName;
    ZeroMemory(&srcName, sizeof(srcName));
    srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    srcName.header.size = sizeof(srcName);
    srcName.header.adapterId = p.sourceInfo.adapterId;
    srcName.header.id = p.sourceInfo.id;
    DisplayConfigGetDeviceInfo(&srcName.header);

    DISPLAYCONFIG_TARGET_DEVICE_NAME tgtName;
    ZeroMemory(&tgtName, sizeof(tgtName));
    tgtName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tgtName.header.size = sizeof(tgtName);
    tgtName.header.adapterId = p.targetInfo.adapterId;
    tgtName.header.id = p.targetInfo.id;
    bool hasTgt = (DisplayConfigGetDeviceInfo(&tgtName.header) == ERROR_SUCCESS);

    bool isInternal = hasTgt && IsInternalTech(tgtName.outputTechnology);
    if (!isInternal) {
      ++extIdx;
    }

    bool isHdr = false;
    AdvColorInfo2 aci2;
    ZeroMemory(&aci2, sizeof(aci2));
    aci2.header.type = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(15);
    aci2.header.size = sizeof(aci2);
    aci2.header.adapterId = p.targetInfo.adapterId;
    aci2.header.id = p.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&aci2.header) == ERROR_SUCCESS) {
      isHdr = (aci2.activeColorMode == 2);
    } else {
      DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO aci;
      ZeroMemory(&aci, sizeof(aci));
      aci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
      aci.header.size = sizeof(aci);
      aci.header.adapterId = p.targetInfo.adapterId;
      aci.header.id = p.targetInfo.id;
      if (DisplayConfigGetDeviceInfo(&aci.header) == ERROR_SUCCESS) {
        isHdr = (aci.advancedColorEnabled != 0) && (aci.wideColorEnforced == 0);
      }
    }

    FormatName(m->name, hasTgt ? tgtName.monitorFriendlyDeviceName : nullptr,
               isInternal, extIdx, isHdr && !isInternal);

    MonEntry* me = FindMonEntry(&enumCtx, srcName.viewGdiDeviceName);
    UINT32 cloneIdx = 0;
    if (me) {
      cloneIdx = me->nextIdx;
      ++me->nextIdx;
    }

    int pct = 0;
    if (isInternal) {
      if (LcdRead(&pct)) {
        m->kind = K_LCD;
      } else if (WmiRead(&pct)) {
        m->kind = K_WMI;
      }
    } else if (isHdr) {
      if (SdrRead(m->adapter, m->targetId, &pct)) {
        m->kind = K_SDR;
      }
    } else if (me) {
      EnsurePhysicals(me);
      if (me->pms && cloneIdx < me->pmCount) {
        HANDLE phys = me->pms[cloneIdx].hPhysicalMonitor;
        me->used[cloneIdx] = 1;
        DWORD ddcMax = 0;
        if (DdcRead(phys, &pct, &ddcMax)) {
          m->kind = K_DDC;
          m->phys = phys;
          m->ddcMax = ddcMax;
        } else {
          DestroyPhysicalMonitor(phys);
        }
      }
    }

    m->target = pct;
    m->applied = pct;
  }

  FreeEnumCtx(&enumCtx);
  HFree(paths);

  out->items = items;
  out->count = static_cast<int>(pathCount);
  return true;
}

void ApplyPending(MonList* l) {
  if (!l || !l->items || l->count <= 0) {
    return;
  }
  bool workerComInit = false;
  for (int i = 0; i < l->count; ++i) {
    Mon* m = &l->items[i];
    if (m->kind == K_NONE) {
      continue;
    }
    LONG t = InterlockedCompareExchange(&m->target, 0, 0);
    if (t == m->applied) {
      continue;
    }
    int pct = Clamp(static_cast<int>(t), 0, 100);
    switch (m->kind) {
      case K_LCD:
        LcdWrite(pct);
        break;
      case K_WMI:
        WmiWrite(pct, &workerComInit);
        break;
      case K_SDR:
        SdrWrite(m->adapter, m->targetId, pct);
        break;
      case K_DDC:
        if (m->phys) {
          DdcWrite(m->phys, pct, m->ddcMax);
        }
        break;
      default:
        break;
    }
    m->applied = t;
  }
}

void FreeList(MonList* l) {
  if (l && l->items) {
    for (int i = 0; i < l->count; ++i) {
      if (l->items[i].phys) {
        DestroyPhysicalMonitor(l->items[i].phys);
        l->items[i].phys = nullptr;
      }
    }
    HFree(l->items);
    l->items = nullptr;
    l->count = 0;
  }
  if (g_wmiSvc) {
    g_wmiSvc->Release();
    g_wmiSvc = nullptr;
  }
}
