#include <windows.h>
#include <unknwn.h>

#include <string>

namespace
{
	HMODULE system_dinput8()
	{
		static HMODULE module = []
		{
			wchar_t dir[MAX_PATH] {};
			GetSystemDirectoryW(dir, MAX_PATH);
			return LoadLibraryW((std::wstring(dir) + L"\\dinput8.dll").c_str());
		}();
		return module;
	}

	template <class Fn>
	Fn real(const char* name)
	{
		HMODULE module = system_dinput8();
		return module != nullptr ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, name))) : nullptr;
	}
}

extern "C"
{
	HRESULT WINAPI proxy_DirectInput8Create(HINSTANCE inst, DWORD version, REFIID riid, LPVOID* out, LPUNKNOWN outer)
	{
		using Fn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
		auto fn = real<Fn>("DirectInput8Create");
		return fn != nullptr ? fn(inst, version, riid, out, outer) : E_FAIL;
	}

	HRESULT WINAPI proxy_DllCanUnloadNow()
	{
		using Fn = HRESULT(WINAPI*)();
		auto fn = real<Fn>("DllCanUnloadNow");
		return fn != nullptr ? fn() : S_FALSE;
	}

	HRESULT WINAPI proxy_DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* out)
	{
		using Fn = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
		auto fn = real<Fn>("DllGetClassObject");
		return fn != nullptr ? fn(clsid, riid, out) : CLASS_E_CLASSNOTAVAILABLE;
	}

	HRESULT WINAPI proxy_DllRegisterServer()
	{
		using Fn = HRESULT(WINAPI*)();
		auto fn = real<Fn>("DllRegisterServer");
		return fn != nullptr ? fn() : E_FAIL;
	}

	HRESULT WINAPI proxy_DllUnregisterServer()
	{
		using Fn = HRESULT(WINAPI*)();
		auto fn = real<Fn>("DllUnregisterServer");
		return fn != nullptr ? fn() : E_FAIL;
	}

	// Exported as data by the real DLL (the c_dfDIJoystick format); forwarded by address.
	LPCVOID WINAPI proxy_GetdfDIJoystick()
	{
		using Fn = LPCVOID(WINAPI*)();
		auto fn = real<Fn>("GetdfDIJoystick");
		return fn != nullptr ? fn() : nullptr;
	}
}
