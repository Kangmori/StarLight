#pragma once
#include <windows.h>

enum Kind { K_NONE, K_LCD, K_WMI, K_SDR, K_DDC };

struct Mon {
  WCHAR name[64];
  Kind kind;
  LUID adapter;
  UINT32 targetId;
  HANDLE phys;              // DDC 用；其他为 nullptr
  DWORD ddcMax;             // VCP 0x10 的最大值
  volatile LONG target;     // 界面写（InterlockedExchange）
  LONG applied;             // 只在持锁时写
};

struct MonList {
  Mon* items;
  int count;
};

bool BuildList(MonList* out);   // 枚举 + 读当前值（写进 target 和 applied）
void ApplyPending(MonList* l);  // 把 target != applied 的项写下去
void FreeList(MonList* l);      // 先 DestroyPhysicalMonitor，再 HeapFree，再释放 WMI 对象
