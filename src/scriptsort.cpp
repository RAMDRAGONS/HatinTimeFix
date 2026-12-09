#include "scriptsort.h"

#include "game.h"
#include "hooks.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <numeric>
#include <vector>

namespace scriptsort
{
	namespace
	{
		using ue3::object::field;

#pragma pack(push, 4)
		struct Frame
		{
			const void* vtable;
			int32_t allow_suppression;
			int32_t suppress_event_tag;
			int32_t auto_emit_line_terminator;
			uint8_t* node;
			void* object;
			const uint8_t* code;
			uint8_t* locals;
			void* previous;
			void* out_parms;
		};
#pragma pack(pop)
		static_assert(offsetof(Frame, node) == ue3::frame::node && offsetof(Frame, code) == ue3::frame::code && sizeof(Frame) == 68);

		struct Delegate
		{
			void* object;
			uint64_t function_name;
		};

		std::atomic<uint64_t> sorts { 0 };
		std::atomic<uint64_t> comparisons { 0 };
		std::atomic<uint64_t> elements { 0 };

		const uint8_t*& code(uint8_t* frame)
		{
			return *reinterpret_cast<const uint8_t**>(frame + ue3::frame::code);
		}

		void step(void* object, uint8_t* frame, void* out)
		{
			const uint8_t opcode = *code(frame)++;
			game::sym.natives[opcode](object, frame, out);
		}

		template <class Fn>
		Fn vfunc(const void* object, size_t slot)
		{
			return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[slot]);
		}

		void copy_value(uint8_t* property, void* dest, const void* src)
		{
			using Fn = void (*)(uint8_t*, void*, const void*, void*, void*, void*);
			vfunc<Fn>(property, ue3::property::copy_complete_value)(property, dest, src, nullptr, nullptr, nullptr);
		}

		void destroy_value(uint8_t* property, void* dest)
		{
			using Fn = void (*)(uint8_t*, void*);
			vfunc<Fn>(property, ue3::property::destroy_value)(property, dest);
		}

		// One delegate call, set up exactly as the engine's Sort does it: both elements copied
		// into the parameters, run on the object calling Sort, parameters destroyed after.
		class Comparer
		{
		public:
			Comparer(void* object, uint8_t* function, uint8_t* inner, const ue3::TArray<uint8_t>* array)
				: object_(object), function_(function), inner_(inner), array_(array), data_(array->data), num_(array->num),
				  element_size_(field<int32_t>(inner, ue3::property::element_size)),
				  parms_size_(field<int32_t>(function, ue3::function::parms_size)),
				  locals_(new uint64_t[(static_cast<size_t>(parms_size_) + 7) / 8 + 1])
			{
			}

			// < 0 when `b` must come before `a`.
			int32_t operator()(const uint8_t* a, const uint8_t* b)
			{
				// The delegate is script and may resize or reallocate the array it is sorting;
				// the element pointers are then stale, so stop comparing and leave it alone.
				if (aborted || array_->data != data_ || array_->num != num_)
				{
					aborted = true;
					return 0;
				}
				auto* locals = reinterpret_cast<uint8_t*>(locals_.get());
				std::memset(locals, 0, parms_size_);
				copy_value(inner_, locals, a);
				copy_value(inner_, locals + element_size_, b);
				Frame frame { game::sym.frame_vtable, 1, 0, 1, function_, object_,
					field<const uint8_t*>(function_, ue3::function::script), locals, nullptr, nullptr };
				int32_t result = 0;
				reinterpret_cast<game::ProcessInternalFn>(game::sym.process_internal)(object_, reinterpret_cast<uint8_t*>(&frame), &result);
				for (uint8_t* p = field<uint8_t*>(function_, ue3::function::constructor_link); p != nullptr;
					 p = field<uint8_t*>(p, ue3::property::constructor_link_next))
				{
					destroy_value(p, locals + field<int32_t>(p, ue3::property::offset));
				}
				++count;
				return result;
			}

			uint64_t count = 0;
			bool aborted = false;

		private:
			void* object_;
			uint8_t* function_;
			uint8_t* inner_;
			const ue3::TArray<uint8_t>* array_;
			const uint8_t* data_;
			int32_t num_;
			int32_t element_size_;
			int32_t parms_size_;
			std::unique_ptr<uint64_t[]> locals_;
		};

		// Bottom-up merge sort of element indices. The delegate always receives the earlier
		// element first and only a negative result moves the later one ahead, as with the
		// engine's adjacent swaps, so equal elements keep their order. Runs that are already
		// in order cost one comparison, so a sorted array takes n - 1 calls.
		std::vector<int32_t> sorted_order(const uint8_t* data, int32_t num, int32_t element_size, Comparer& compare)
		{
			std::vector<int32_t> order(num);
			std::iota(order.begin(), order.end(), 0);
			std::vector<int32_t> merged(num);
			const auto element = [&](int32_t index) { return data + static_cast<ptrdiff_t>(index) * element_size; };
			for (int32_t width = 1; width < num; width *= 2)
			{
				for (int32_t lo = 0; lo + width < num; lo += 2 * width)
				{
					const int32_t mid = lo + width;
					const int32_t hi = std::min(lo + 2 * width, num);
					if (compare(element(order[mid - 1]), element(order[mid])) >= 0)
					{
						continue;
					}
					int32_t i = lo;
					int32_t j = mid;
					int32_t k = lo;
					while (i < mid && j < hi)
					{
						merged[k++] = compare(element(order[i]), element(order[j])) < 0 ? order[j++] : order[i++];
					}
					while (i < mid)
					{
						merged[k++] = order[i++];
					}
					while (j < hi)
					{
						merged[k++] = order[j++];
					}
					std::copy(merged.begin() + lo, merged.begin() + hi, order.begin() + lo);
				}
			}
			return order;
		}
	}

	void exec_sort(void* object, uint8_t* frame, void* result)
	{
		const uint8_t* const start = code(frame);
		// Anything unusual goes to the engine's own Sort, which reports script errors; the
		// expressions it re-evaluates are a variable and a delegate.
		const auto engine_sort = [&] {
			code(frame) = start;
			hooks::original::exec_sort(object, frame, result);
		};

		*game::sym.gprop_object = object;
		*game::sym.gproperty = nullptr;
		step(object, frame, nullptr);
		uint8_t* array_property = *game::sym.gproperty;
		auto* array = static_cast<ue3::TArray<uint8_t>*>(*game::sym.gprop_addr);
		if (array_property == nullptr || array == nullptr
			|| (field<uint32_t>(field<const void*>(array_property, ue3::object::klass), ue3::object::class_cast_flags) & ue3::object::cast_array_property) == 0)
		{
			engine_sort();
			return;
		}
		uint8_t* inner = field<uint8_t*>(array_property, ue3::property::array_inner);
		const int32_t element_size = field<int32_t>(inner, ue3::property::element_size);

		code(frame) += 2; // skip offset past the arguments
		Delegate delegate {};
		step(object, frame, &delegate);
		++code(frame); // EX_EndFunctionParms
		if (*code(frame) == 0x41) // EX_DebugInfo
		{
			step(field<void*>(frame, ue3::frame::object), frame, nullptr);
		}
		using IsPendingKillFn = int32_t (*)(void*);
		uint8_t* function = delegate.function_name != 0 && delegate.object != nullptr
				&& vfunc<IsPendingKillFn>(delegate.object, ue3::object::is_pending_kill)(delegate.object) == 0
			? game::sym.find_function(delegate.object, delegate.function_name, 0)
			: nullptr;
		// Both elements are copied into the delegate's parameters; a function whose parameters
		// cannot hold them goes to the engine.
		if (function == nullptr || element_size <= 0 || field<int32_t>(function, ue3::function::parms_size) < 2 * element_size)
		{
			engine_sort();
			return;
		}

		std::memset(result, 0, element_size);
		const int32_t num = array->num;
		if (num <= 0)
		{
			return;
		}
		Comparer compare(object, function, inner, array);
		const std::vector<int32_t> order = sorted_order(array->data, num, element_size, compare);
		if (compare.aborted)
		{
			return;
		}
		bool moved = false;
		for (int32_t i = 0; i < num && !moved; ++i)
		{
			moved = order[i] != i;
		}
		if (moved)
		{
			// Script-visible types (strings, arrays, names, object references) are bitwise
			// relocatable, as the engine's own TArray insert and remove assume.
			const size_t size = static_cast<size_t>(element_size);
			std::unique_ptr<uint8_t[]> sorted(new uint8_t[size * num]);
			for (int32_t i = 0; i < num; ++i)
			{
				std::memcpy(sorted.get() + size * i, array->data + size * order[i], size);
			}
			std::memcpy(array->data, sorted.get(), size * num);
		}
		// The engine's Sort leaves a copy of the first element in its result.
		copy_value(inner, result, array->data);

		sorts.fetch_add(1, std::memory_order_relaxed);
		comparisons.fetch_add(compare.count, std::memory_order_relaxed);
		elements.fetch_add(static_cast<uint64_t>(num), std::memory_order_relaxed);
	}

	void report()
	{
		if (sorts.load() != 0)
		{
			logx::write("script array Sort: %llu sorts of %llu elements in total, %llu comparisons",
				static_cast<unsigned long long>(sorts.load()), static_cast<unsigned long long>(elements.load()),
				static_cast<unsigned long long>(comparisons.load()));
		}
	}
}
