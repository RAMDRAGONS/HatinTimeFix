#include "locfiles.h"

#include "game.h"
#include "log.h"

#include <windows.h>

#include <atomic>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace locfiles
{
	namespace
	{
		// Folders and file names are keyed by a 64-bit hash of their lower-case form, so a
		// lookup (tens of millions per startup) neither allocates nor copies; collisions
		// among a few hundred thousand names are not a practical concern at 64 bits.
		struct Folder
		{
			bool exists;
			std::unordered_set<uint64_t> names;
		};

		SRWLOCK lock = SRWLOCK_INIT;
		std::unordered_map<uint64_t, Folder> folders;
		std::atomic<uint64_t> answered { 0 };
		std::atomic<uint64_t> passed { 0 };

		constexpr uint64_t fnv_offset = 0xCBF29CE484222325ull;
		constexpr uint64_t fnv_prime = 0x100000001B3ull;

		wchar_t fold(wchar_t c)
		{
			if (c < 0x80)
			{
				return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + 32) : c;
			}
			return static_cast<wchar_t>(towlower(c));
		}

		uint64_t hash_lower(const wchar_t* begin, const wchar_t* end)
		{
			uint64_t h = fnv_offset;
			for (const wchar_t* p = begin; p < end; ++p)
			{
				h = (h ^ static_cast<uint16_t>(fold(*p))) * fnv_prime;
			}
			return h;
		}

		Folder list(const std::wstring& folder)
		{
			Folder result { false, {} };
			WIN32_FIND_DATAW found;
			HANDLE find = FindFirstFileExW((folder + L"\\*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
			if (find == INVALID_HANDLE_VALUE)
			{
				return result;
			}
			result.exists = true;
			do
			{
				if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
				{
					const wchar_t* n = found.cFileName;
					result.names.insert(hash_lower(n, n + wcslen(n)));
				}
			} while (FindNextFileW(find, &found));
			FindClose(find);
			return result;
		}

		struct Parts
		{
			const wchar_t* folder_end; // the separator before the file name
			uint64_t folder;
			uint64_t name;
		};

		// True when `filename` is <path>\<LANG>\<Package>.<lang>, the localization layout,
		// where the folder is named after the extension.
		bool split(const wchar_t* filename, Parts& parts)
		{
			if (filename == nullptr)
			{
				return false;
			}
			const wchar_t* end = filename + wcslen(filename);
			const wchar_t* slash = end;
			while (slash > filename && slash[-1] != L'\\' && slash[-1] != L'/')
			{
				--slash;
			}
			const wchar_t* dot = end;
			while (dot > slash && dot[-1] != L'.')
			{
				--dot;
			}
			if (slash == filename || dot == slash)
			{
				return false;
			}
			const wchar_t* parent = slash - 1;
			while (parent > filename && parent[-1] != L'\\' && parent[-1] != L'/')
			{
				--parent;
			}
			const size_t ext_len = static_cast<size_t>(end - dot);
			if (ext_len == 0 || static_cast<size_t>(slash - 1 - parent) != ext_len || _wcsnicmp(parent, dot, ext_len) != 0)
			{
				return false;
			}
			parts.folder_end = slash - 1;
			parts.folder = hash_lower(filename, slash - 1);
			parts.name = hash_lower(slash, end);
			return true;
		}
	}

	namespace
	{
		bool missing(const wchar_t* filename, const Parts& parts)
		{
			AcquireSRWLockShared(&lock);
			auto it = folders.find(parts.folder);
			const bool listed = it != folders.end();
			bool result = listed && (!it->second.exists || it->second.names.count(parts.name) == 0);
			ReleaseSRWLockShared(&lock);
			if (!listed)
			{
				Folder folder = list(std::wstring(filename, parts.folder_end));
				result = !folder.exists || folder.names.count(parts.name) == 0;
				AcquireSRWLockExclusive(&lock);
				folders.try_emplace(parts.folder, std::move(folder));
				ReleaseSRWLockExclusive(&lock);
			}
			return result;
		}

		// Filtered path lists alias the engine's path strings; they are only valid for the
		// array they were built from.
		std::recursive_mutex scope_mutex;
		int scope_depth = 0;
		ue3::TArray<ue3::FString> source {};
		std::unordered_map<uint64_t, std::vector<ue3::FString>> filtered;
		// Set when the cached lists went stale while a scope had the engine iterating one of
		// them; they are dropped once the outermost scope ends.
		bool filtered_stale = false;
		std::atomic<uint64_t> scoped_calls { 0 };
		std::atomic<uint64_t> paths_skipped { 0 };

		ue3::TArray<ue3::FString>* localization_paths()
		{
			uint8_t* gsys = game::sym.gsys != nullptr ? static_cast<uint8_t*>(*game::sym.gsys) : nullptr;
			return gsys != nullptr ? reinterpret_cast<ue3::TArray<ue3::FString>*>(gsys + ue3::system::localization_paths) : nullptr;
		}

		bool has_file(const ue3::FString& path, const wchar_t* lang, const wchar_t* package)
		{
			std::wstring filename = path.c_str();
			filename.append(L"\\").append(lang).append(L"\\").append(package).append(L".").append(lang);
			Parts parts;
			return !split(filename.c_str(), parts) || !missing(filename.c_str(), parts);
		}

		// Caller holds scope_mutex. An active scope points the engine at one of the lists, so
		// they can only be freed once no scope is open.
		void drop_filtered()
		{
			if (scope_depth > 0)
			{
				filtered_stale = true;
				return;
			}
			filtered.clear();
			filtered_stale = false;
		}

		// Caller holds scope_mutex.
		const std::vector<ue3::FString>& paths_for(const wchar_t* package, const wchar_t* lang)
		{
			const wchar_t* end = package + wcslen(package);
			const bool other_lang = _wcsicmp(lang, L"INT") != 0;
			const uint64_t key = hash_lower(package, end) ^ (other_lang ? hash_lower(lang, lang + wcslen(lang)) * fnv_prime : 0);
			auto [it, added] = filtered.try_emplace(key);
			if (added)
			{
				for (int32_t i = 0; i < source.num; ++i)
				{
					const ue3::FString& path = source.data[i];
					if (has_file(path, L"INT", package) || (other_lang && has_file(path, lang, package)))
					{
						it->second.push_back(path);
					}
				}
			}
			return it->second;
		}
	}

	bool known_missing(const wchar_t* filename)
	{
		Parts parts;
		if (!split(filename, parts))
		{
			passed.fetch_add(1, std::memory_order_relaxed);
			return false;
		}
		const bool result = missing(filename, parts);
		(result ? answered : passed).fetch_add(1, std::memory_order_relaxed);
		return result;
	}

	PathScope::PathScope(const wchar_t* package, const wchar_t* lang)
	{
		ue3::TArray<ue3::FString>* paths = localization_paths();
		if (paths == nullptr || package == nullptr || *package == L'\0')
		{
			return;
		}
		scope_mutex.lock();
		if (scope_depth == 0 && (paths->data != source.data || paths->num != source.num))
		{
			source = *paths;
			drop_filtered();
		}
		// Stale lists may miss a file created since; the full list is always right.
		if (filtered_stale)
		{
			scope_mutex.unlock();
			return;
		}
		const std::vector<ue3::FString>& subset = paths_for(package, lang != nullptr && *lang != L'\0' ? lang : L"INT");
		previous_data_ = paths->data;
		previous_num_ = paths->num;
		paths->data = const_cast<ue3::FString*>(subset.data());
		paths->num = static_cast<int32_t>(subset.size());
		++scope_depth;
		active_ = true;
		scoped_calls.fetch_add(1, std::memory_order_relaxed);
		paths_skipped.fetch_add(static_cast<uint64_t>(source.num) - subset.size(), std::memory_order_relaxed);
	}

	PathScope::~PathScope()
	{
		if (!active_)
		{
			return;
		}
		ue3::TArray<ue3::FString>* paths = localization_paths();
		paths->data = previous_data_;
		paths->num = previous_num_;
		--scope_depth;
		if (filtered_stale)
		{
			drop_filtered();
		}
		scope_mutex.unlock();
	}

	void note_created(const wchar_t* filename)
	{
		Parts parts;
		if (!split(filename, parts))
		{
			return;
		}
		{
			std::lock_guard scope_lock(scope_mutex);
			drop_filtered();
		}
		AcquireSRWLockExclusive(&lock);
		auto it = folders.find(parts.folder);
		if (it != folders.end())
		{
			it->second.exists = true;
			it->second.names.insert(parts.name);
		}
		ReleaseSRWLockExclusive(&lock);
	}

	void invalidate()
	{
		AcquireSRWLockExclusive(&lock);
		folders.clear();
		ReleaseSRWLockExclusive(&lock);
		std::lock_guard scope_lock(scope_mutex);
		drop_filtered();
	}

	void report()
	{
		AcquireSRWLockShared(&lock);
		const size_t listed = folders.size();
		ReleaseSRWLockShared(&lock);
		logx::write("localization lookups: %llu answered as missing without the disk, %llu passed to the engine; %zu folders listed",
			static_cast<unsigned long long>(answered.load()), static_cast<unsigned long long>(passed.load()), listed);
		logx::write("localization path filter: %llu lookups, %llu path probes skipped", static_cast<unsigned long long>(scoped_calls.load()),
			static_cast<unsigned long long>(paths_skipped.load()));
	}
}
