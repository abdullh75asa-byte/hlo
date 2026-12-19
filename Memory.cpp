#include "Memory.hpp"
#include "../Render/kaanlar.h"

// ============================================
// NT-API based memory operations (bypass user-mode hooks)
// Anti-cheats hook ReadProcessMemory/WriteProcessMemory in user-mode;
// calling the Nt* equivalents directly from ntdll skips those hooks.
// ============================================
typedef LONG NTSTATUS_T;
typedef NTSTATUS_T(NTAPI* pNtReadVirtualMemory)(HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);
typedef NTSTATUS_T(NTAPI* pNtWriteVirtualMemory)(HANDLE, PVOID, PVOID, SIZE_T, PSIZE_T);

static pNtReadVirtualMemory  fnNtRead  = nullptr;
static pNtWriteVirtualMemory fnNtWrite = nullptr;
static bool ntApiResolved = false;

static void ResolveNtApi()
{
	if (ntApiResolved) return;
	ntApiResolved = true;
	HMODULE hNtdll = GetModuleHandleA("ntdll.dll");
	if (hNtdll)
	{
		fnNtRead  = (pNtReadVirtualMemory)GetProcAddress(hNtdll, "NtReadVirtualMemory");
		fnNtWrite = (pNtWriteVirtualMemory)GetProcAddress(hNtdll, "NtWriteVirtualMemory");
	}
}

struct TGetWindowHandleData
{
	DWORD Pid;
	std::wstring WindowName;
	HWND hWnd;
};

HANDLE AttachedProcessHandle;
DWORD AttachedProcessPid;

BOOL CALLBACK EnumWindowsCallback(HWND Handle, LPARAM lParam)
{
	TGetWindowHandleData& Data = *(TGetWindowHandleData*)lParam;

	// Searching For Name
	if (Data.Pid == 0)
	{
		int Length = SafeCall(GetWindowTextLength)(Handle);
		if (Length == 0)
			return true;

		std::wstring Buffer(Length + 1, L'\0');

		SafeCall(GetWindowText)(Handle, &Buffer[0], Length + 1);

		if (Data.WindowName != Buffer)
			return true;

		Data.hWnd = Handle;
		return false;
	}
	else // Searching for Pid
	{
		DWORD Pid;
		SafeCall(GetWindowThreadProcessId)(Handle, &Pid);

		if (Data.Pid != Pid)
			return true;

		Data.hWnd = Handle;
		return false;
	}

	return true;
}

namespace M_base
{
	HWND mem::GetWindowHandleByPID(int Pid)
	{
		TGetWindowHandleData HandleData;
		HandleData.Pid = Pid;
		HandleData.WindowName = xorstr_(L"");
		HandleData.hWnd = NULL;

		SafeCall(EnumWindows)(EnumWindowsCallback, (LPARAM)&HandleData);
		return HandleData.hWnd;
	}

	HWND mem::GetWindowHandleByName(std::wstring WindowName)
	{
		TGetWindowHandleData HandleData;
		HandleData.Pid = 0;
		HandleData.WindowName = WindowName;
		HandleData.hWnd = NULL;

		SafeCall(EnumWindows)(EnumWindowsCallback, (LPARAM)&HandleData);
		return HandleData.hWnd;
	}

	DWORD mem::GetProcessPidByName(std::wstring ProcessName)
	{
		HANDLE hSnapshot = SafeCall(CreateToolhelp32Snapshot)(TH32CS_SNAPPROCESS, 0);
		if (!hSnapshot || hSnapshot == INVALID_HANDLE_VALUE || hSnapshot == ((HANDLE)(LONG_PTR)ERROR_BAD_LENGTH))
		{

			return 0;
		}

		DWORD Pid;
		PROCESSENTRY32 ProcessEntry;
		ProcessEntry.dwSize = sizeof(ProcessEntry);
		if (SafeCall(Process32First)(hSnapshot, &ProcessEntry))
		{
			while (_wcsicmp(ProcessEntry.szExeFile, ProcessName.c_str()))
			{
				if (!SafeCall(Process32Next)(hSnapshot, &ProcessEntry))
				{
					SafeCall(CloseHandle)(hSnapshot);
					return 0;
				}
			}

			Pid = ProcessEntry.th32ProcessID;
		}
		else
		{
			SafeCall(CloseHandle)(hSnapshot);
			return 0;
		}

		SafeCall(CloseHandle)(hSnapshot);
		return Pid;
	}

	uint64_t mem::GetModuleBaseByName(DWORD Pid, std::wstring ModuleName)
	{
		HANDLE hSnapshot = SafeCall(CreateToolhelp32Snapshot)(TH32CS_SNAPMODULE, Pid);
		if (!hSnapshot || hSnapshot == INVALID_HANDLE_VALUE || hSnapshot == ((HANDLE)(LONG_PTR)ERROR_BAD_LENGTH))
		{

			return 0;
		}

		uint64_t ModuleBase;
		MODULEENTRY32 ModuleEntry;
		ModuleEntry.dwSize = sizeof(ModuleEntry);
		if (SafeCall(Module32First)(hSnapshot, &ModuleEntry))
		{
			while (_wcsicmp(ModuleEntry.szModule, ModuleName.c_str()))
			{
				if (!SafeCall(Module32Next)(hSnapshot, &ModuleEntry))
				{
					SafeCall(CloseHandle)(hSnapshot);
					return 0;
				}
			}

			ModuleBase = (uint64_t)ModuleEntry.modBaseAddr;
		}
		else
		{
			SafeCall(CloseHandle)(hSnapshot);
			return 0;
		}

		SafeCall(CloseHandle)(hSnapshot);
		return ModuleBase;
	}

	void mem::AttachProces(DWORD Pid)
	{
		AttachedProcessHandle = OpenProcess(PROCESS_ALL_ACCESS, false, Pid);
		AttachedProcessPid = Pid;
	}

	HANDLE mem::GetAttachedHandle()
	{
		return AttachedProcessHandle;
	}

	void mem::DetachProcess()
	{
		CloseHandle(AttachedProcessHandle);
		AttachedProcessHandle = nullptr;
		AttachedProcessPid = 0x0;
	}

	bool mem::ReadProcessMemoryImpl(uint64_t ReadAddress, LPVOID Read, SIZE_T Size)
	{
		if (!Read || Size == 0)
			return false;

		if (AttachedProcessHandle && AttachedProcessPid)
		{
			if (ReadProcessMemory(AttachedProcessHandle, (LPVOID)ReadAddress, Read, Size, NULL))
				return true;
		}

		// ---------------------------------------------------------------
		// ONCE BURASI BOS'TI.
		//
		// Okuma basarisiz oldugunda (gecersiz adres, henuz attach
		// olunmamis, oyun yeniden baslamis) veya hic denenmeden cikildiginda
		// HEDEF BUFFER HIC DOLDURULMUYORDU. Cagiran taraf stack'te
		// baslatmamis bir tamponu oyun verisi sanip ayristiriyordu:
		//
		//   - rastgele konum / isim / sayi
		//   - ayni yerde calistiginda farkli sonuc (stack'te ne vardiyse)
		//   - buffer'daki rastgele bir deger pointer gibi kullanilirsa CRASH
		//
		// Simdi basarisizlikta tampon SIFIRLANIR. Boylece cagiran taraf
		// "okuma basarisiz, veri yok" durumunu deterministik olarak gorur,
		// rastgele veri isleyemez.
		// ---------------------------------------------------------------
		memset(Read, 0, Size);
		return false;
	}

// ============================================
//  Imza tabanli kesif - build listesinden bagimsiz
// ============================================

// Not: signature'daki 0x00 = WILDCARD. 0x00'i literal saymak imzayi
// bulamaz (rip-relative displacement'lar neredeyse hicbir zaman 0 degildir).
// Okuma parcali: modul ~105 MB, tek seferde RPM basarisiz oluyor.
uintptr_t mem::FindSignature(const std::vector<uint8_t>& sig,
	uint64_t modBase, uint32_t modSize)
{
	if (!modBase || modSize == 0 || sig.empty())
		return 0;

	const uint32_t CHUNK = 0x40000;   // 256 KB
	const uint32_t OVER  = 64;        // imza uzunlugu kadar tasma
	std::vector<uint8_t> buf(CHUNK + OVER);

	for (uint32_t off = 0; off + CHUNK < modSize; off += CHUNK)
	{
		const uint32_t want = (off + CHUNK + OVER > modSize)
			? (modSize - off) : (CHUNK + OVER);

		SIZE_T got = 0;
		if (!ReadProcessMemory(AttachedProcessHandle,
			(LPCVOID)(modBase + off), buf.data(), want, &got))
			continue;
		if (got < sig.size())
			continue;

		const size_t last = got - sig.size();
		for (size_t i = 0; i <= last; i++)
		{
			bool ok = true;
			for (size_t j = 0; j < sig.size(); j++)
			{
				if (sig[j] == 0x00) continue;              // wildcard
				if (buf[i + j] != sig[j]) { ok = false; break; }
			}
			if (ok) return modBase + off + i;
		}
	}
	return 0;
}

uint64_t mem::ResolveRIPRel(uint64_t instrAddr, int opcodeLen)
{
	if (!instrAddr) return 0;
	int32_t disp = 0;
	if (!ReadProcessMemory(AttachedProcessHandle,
		(LPCVOID)(instrAddr + opcodeLen), &disp, 4, nullptr))
		return 0;
	return instrAddr + opcodeLen + 4 + disp;
}

	bool mem::WriteProcessMemoryImpl(uint64_t WriteAddress, LPVOID Value, SIZE_T Size)
	{
		if (AttachedProcessHandle && AttachedProcessPid)
		{
			if (WriteProcessMemory(AttachedProcessHandle, (LPVOID)WriteAddress, Value, Size, NULL))
			{
				return true;
			}
		}

		return false;
	}

	std::string mem::ReadProcessMemoryString(uint64_t ReadAddress, SIZE_T StringSize)
	{
		const int BufferSize = 256;

		char Buffer[BufferSize];

		int BytesRead = 0;

		while (BytesRead < BufferSize && BytesRead < StringSize)
		{
			char Character;
			ReadProcessMemoryImpl((uint64_t)ReadAddress + BytesRead, &Character, sizeof(char));
			Buffer[BytesRead] = Character;

			if (Character == '\0')
				break;

			BytesRead++;
		}

		return std::string(Buffer);
	}
}