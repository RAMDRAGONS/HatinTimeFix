#include "scriptmodlist.h"

#include "game.h"
#include "log.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

namespace scriptmodlist
{
	namespace
	{
		using ue3::FString;
		template <class T>
		using TArray = ue3::TArray<T>;

		template <class T>
		const T& at(const uint8_t* base, size_t offset)
		{
			return *reinterpret_cast<const T*>(base + offset);
		}

		bool same_string(const uint8_t* a, const uint8_t* b, size_t offset)
		{
			const FString& x = at<FString>(a, offset);
			const FString& y = at<FString>(b, offset);
			return x.num == y.num && (x.num == 0 || wmemcmp(x.data, y.data, static_cast<size_t>(x.num)) == 0);
		}

		bool same_bytes(const uint8_t* a, const uint8_t* b, size_t offset, size_t size)
		{
			return memcmp(a + offset, b + offset, size) == 0;
		}

		bool same_pod_array(const uint8_t* a, const uint8_t* b, size_t offset, size_t element)
		{
			const auto& x = at<TArray<uint8_t>>(a, offset);
			const auto& y = at<TArray<uint8_t>>(b, offset);
			return x.num == y.num && (x.num == 0 || memcmp(x.data, y.data, static_cast<size_t>(x.num) * element) == 0);
		}

		bool same_string_array(const uint8_t* a, const uint8_t* b, size_t offset)
		{
			const auto& x = at<TArray<uint8_t>>(a, offset);
			const auto& y = at<TArray<uint8_t>>(b, offset);
			if (x.num != y.num)
			{
				return false;
			}
			for (int32_t i = 0; i < x.num; ++i)
			{
				if (!same_string(x.data, y.data, static_cast<size_t>(i) * sizeof(FString)))
				{
					return false;
				}
			}
			return true;
		}

		// Element arrays of FGameModInfo, as its copy constructor (0x140102B10) and
		// destructor lay them out.
		bool same_array_84(const uint8_t* a, const uint8_t* b, size_t offset)
		{
			const auto& x = at<TArray<uint8_t>>(a, offset);
			const auto& y = at<TArray<uint8_t>>(b, offset);
			if (x.num != y.num)
			{
				return false;
			}
			for (int32_t i = 0; i < x.num; ++i)
			{
				const uint8_t* p = x.data + i * 84;
				const uint8_t* q = y.data + i * 84;
				if (!same_string(p, q, 0) || !same_string(p, q, 16) || !same_string(p, q, 32) || !same_bytes(p, q, 48, 4)
					|| !same_pod_array(p, q, 52, 4) || !same_string_array(p, q, 68))
				{
					return false;
				}
			}
			return true;
		}

		bool same_array_48(const uint8_t* a, const uint8_t* b, size_t offset)
		{
			const auto& x = at<TArray<uint8_t>>(a, offset);
			const auto& y = at<TArray<uint8_t>>(b, offset);
			if (x.num != y.num)
			{
				return false;
			}
			for (int32_t i = 0; i < x.num; ++i)
			{
				const uint8_t* p = x.data + i * 48;
				const uint8_t* q = y.data + i * 48;
				if (!same_bytes(p, q, 0, 8) || !same_string(p, q, 8) || !same_string(p, q, 24) || !same_bytes(p, q, 40, 8))
				{
					return false;
				}
			}
			return true;
		}

		// Every field FGameModInfo's copy constructor copies.
		bool same_mod(const uint8_t* a, const uint8_t* b)
		{
			for (size_t offset = 0; offset < 112; offset += 16)
			{
				if (!same_string(a, b, offset))
				{
					return false;
				}
			}
			if (!same_bytes(a, b, 112, 16))
			{
				return false;
			}
			for (size_t offset = 128; offset <= 304; offset += 16)
			{
				if (!same_string(a, b, offset))
				{
					return false;
				}
			}
			// Only the low 16 bits of the bitfield word are copied.
			const uint32_t bits_a = at<uint32_t>(a, 352) & 0xFFFF;
			const uint32_t bits_b = at<uint32_t>(b, 352) & 0xFFFF;
			return same_string_array(a, b, 320) && same_string_array(a, b, 336) && bits_a == bits_b && same_string(a, b, 356)
				&& same_bytes(a, b, 372, 24) && same_array_84(a, b, 396) && same_array_48(a, b, 412) && same_pod_array(a, b, 428, 36)
				&& same_bytes(a, b, 444, 8) && same_pod_array(a, b, 452, 8);
		}

		bool same_list(const TArray<uint8_t>& a, const TArray<uint8_t>& b)
		{
			if (a.num != b.num)
			{
				return false;
			}
			for (int32_t i = 0; i < a.num; ++i)
			{
				if (!same_mod(a.data + i * ue3::mod_info::size, b.data + i * ue3::mod_info::size))
				{
					return false;
				}
			}
			return true;
		}

		TArray<uint8_t> clone(const TArray<uint8_t>& source)
		{
			TArray<uint8_t> copy {};
			if (source.num <= 0)
			{
				return copy;
			}
			copy.data = static_cast<uint8_t*>(game::sym.app_realloc(nullptr, static_cast<uint32_t>(source.num) * ue3::mod_info::size, 8));
			for (int32_t i = 0; i < source.num; ++i)
			{
				game::sym.mod_info_copy(copy.data + i * ue3::mod_info::size, source.data + i * ue3::mod_info::size);
			}
			copy.num = source.num;
			copy.max = source.num;
			return copy;
		}

		struct Master
		{
			Master(TArray<uint8_t> copy, uint64_t number) : list(copy), generation(number) {}
			~Master()
			{
				game::sym.mod_array_destroy(&list);
			}
			Master(const Master&) = delete;
			Master& operator=(const Master&) = delete;

			TArray<uint8_t> list;
			uint64_t generation;
		};

		constexpr size_t pool_size = 2;

		std::mutex mutex;
		std::shared_ptr<const Master> master;
		uint64_t generation = 0;
		struct Ready
		{
			TArray<uint8_t> list;
			uint64_t generation;
		};
		std::deque<Ready> ready;
		std::vector<TArray<uint8_t>> trash;
		HANDLE wake = nullptr;
		std::once_flag started;

		std::atomic<uint64_t> served { 0 };
		std::atomic<uint64_t> empty { 0 };
		std::atomic<uint64_t> changed { 0 };

		// Builds copies of the master and frees copies that went stale, off the game thread.
		DWORD WINAPI worker(void*)
		{
			for (;;)
			{
				WaitForSingleObject(wake, INFINITE);
				for (;;)
				{
					std::shared_ptr<const Master> source;
					std::vector<TArray<uint8_t>> discard;
					{
						std::lock_guard lock(mutex);
						discard.swap(trash);
						if (master != nullptr && ready.size() < pool_size)
						{
							source = master;
						}
					}
					for (TArray<uint8_t>& list : discard)
					{
						game::sym.mod_array_destroy(&list);
					}
					if (source == nullptr)
					{
						break;
					}
					Ready copy { clone(source->list), source->generation };
					std::lock_guard lock(mutex);
					if (copy.generation == generation)
					{
						ready.push_back(copy);
					}
					else
					{
						trash.push_back(copy.list);
					}
				}
			}
		}

		void start()
		{
			wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			HANDLE thread = wake != nullptr ? CreateThread(nullptr, 0, &worker, nullptr, 0, nullptr) : nullptr;
			if (thread == nullptr)
			{
				logx::write("script mod list copies: cannot start the worker (%lu)", GetLastError());
				return;
			}
			SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
			CloseHandle(thread);
		}
	}

	bool take(ue3::TArray<uint8_t>* out)
	{
		std::call_once(started, &start);
		if (wake == nullptr)
		{
			return false;
		}
		EnterCriticalSection(game::sym.mod_list_lock);
		const TArray<uint8_t>& live = *game::sym.loaded_game_mods;
		bool result = false;
		{
			std::lock_guard lock(mutex);
			if (master != nullptr && same_list(master->list, live))
			{
				if (!ready.empty())
				{
					*out = ready.front().list;
					ready.pop_front();
					result = true;
				}
			}
			else
			{
				// A one-off extra copy each time the list changes.
				master = std::make_shared<const Master>(clone(live), ++generation);
				for (Ready& stale : ready)
				{
					trash.push_back(stale.list);
				}
				ready.clear();
				changed.fetch_add(1, std::memory_order_relaxed);
			}
		}
		LeaveCriticalSection(game::sym.mod_list_lock);
		(result ? served : empty).fetch_add(1, std::memory_order_relaxed);
		SetEvent(wake);
		return result;
	}

	void report()
	{
		const uint64_t total = served.load() + empty.load();
		if (total != 0)
		{
			logx::write("script GetModList: %llu of %llu calls given a prepared copy; the list changed %llu times",
				static_cast<unsigned long long>(served.load()), static_cast<unsigned long long>(total), static_cast<unsigned long long>(changed.load()));
		}
	}
}
