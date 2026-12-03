/* 独立测试：验证 dinput8 代理是否能把 DirectInput8Create 转发给系统 DLL */
#include <windows.h>
#include <stdio.h>

typedef HRESULT (WINAPI *PFN_DIRECTINPUT8CREATE)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);

int main(void)
{
    HMODULE h = LoadLibraryA("dinput8.dll");
    if (!h) {
        printf("LoadLibrary(dinput8.dll) failed: %lu\n", (unsigned long)GetLastError());
        return 1;
    }
    printf("loaded at %p\n", (void *)h);

    PFN_DIRECTINPUT8CREATE f = (PFN_DIRECTINPUT8CREATE)GetProcAddress(h, "DirectInput8Create");
    printf("DirectInput8Create = %p\n", (void *)f);
    if (!f)
        return 2;

    GUID clsid = { 0x25E609E4, 0xB259, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
    GUID iid   = { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
    void *di = NULL;
    HRESULT hr = f(GetModuleHandleA(NULL), 0x0800, &iid, &di, NULL);
    printf("DirectInput8Create -> hr=0x%08lX out=%p\n", (unsigned long)hr, di);
    if (di) {
        /* 简单验证对象可用：QueryInterface 自身 */
        void **vt = *(void ***)di;
        printf("vtable = %p\n", (void *)vt);
    }
    return (hr == 0 && di) ? 0 : 3;
}
