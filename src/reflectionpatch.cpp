#include "reflectionpatch.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string>

namespace reflectionpatch
{
	namespace
	{
		constexpr uint32_t version_ps_3_0 = 0xFFFF0300;
		constexpr uint32_t end_token = 0x0000FFFF;
		constexpr uint32_t comment_opcode = 0xFFFE;

		enum Opcode : uint32_t
		{
			op_mov = 1,
			op_add = 2,
			op_mad = 4,
			op_mul = 5,
			op_rcp = 6,
			op_dp3 = 8,
			op_dp4 = 9,
			op_min = 10,
			op_max = 11,
			op_log = 15,
			op_lrp = 18,
			op_frc = 19,
			op_call = 25,
			op_callnz = 26,
			op_loop = 27,
			op_ret = 28,
			op_endloop = 29,
			op_label = 30,
			op_dcl = 31,
			op_pow = 32,
			op_nrm = 36,
			op_rep = 38,
			op_endrep = 39,
			op_if = 40,
			op_ifc = 41,
			op_else = 42,
			op_endif = 43,
			op_break = 44,
			op_breakc = 45,
			op_defb = 47,
			op_defi = 48,
			op_texkill = 65,
			op_def = 81,
			op_cmp = 88,
			op_dp2add = 90,
			op_setp = 94,
			op_texldl = 95,
			op_breakp = 96,
		};

		enum RegisterType : uint32_t
		{
			type_temp = 0,
			type_input = 1,
			type_const = 2,
			type_const_int = 7,
			type_color_out = 8,
			type_sampler = 10,
			type_misc = 17,
		};

		// Of op_ifc and op_breakc.
		constexpr uint32_t compare_equal = 2u << 16;
		constexpr uint32_t compare_at_least = 3u << 16;
		constexpr uint32_t compare_less = 4u << 16;
		constexpr uint32_t compare_not_equal = 5u << 16;
		constexpr uint32_t compare_mask = 7u << 16;

		constexpr uint32_t swizzle_xyzw = 0xE4;
		constexpr uint32_t swizzle_xyxx = 0x04;
		constexpr uint32_t swizzle_xyxy = 0x44;
		constexpr uint32_t swizzle_zwzw = 0xEE;
		constexpr uint32_t modifier_negate = 1;
		constexpr uint32_t modifier_abs = 11;
		constexpr uint32_t result_saturate = 1;

		uint32_t register_type(uint32_t token)
		{
			return ((token >> 28) & 7) | ((token >> 8) & 0x18);
		}

		uint32_t register_number(uint32_t token)
		{
			return token & 0x7FF;
		}

		uint32_t write_mask(uint32_t token)
		{
			return (token >> 16) & 15;
		}

		uint32_t swizzle_of(uint32_t token, uint32_t component)
		{
			return (token >> (16 + component * 2)) & 3;
		}

		uint32_t source_modifier(uint32_t token)
		{
			return (token >> 24) & 15;
		}

		uint32_t register_token(uint32_t type, uint32_t number)
		{
			return 0x80000000u | ((type & 7) << 28) | ((type & 0x18) << 8) | number;
		}

		uint32_t dst(uint32_t type, uint32_t number, uint32_t mask = 15, uint32_t modifier = 0)
		{
			return register_token(type, number) | (mask << 16) | (modifier << 20);
		}

		uint32_t src(uint32_t type, uint32_t number, uint32_t swizzle = swizzle_xyzw, uint32_t modifier = 0)
		{
			return register_token(type, number) | (swizzle << 16) | (modifier << 24);
		}

		// One component in all four places.
		constexpr uint32_t all(uint32_t component)
		{
			return component * 0x55;
		}

		struct Instruction
		{
			size_t at;
			uint32_t opcode;
			uint32_t length; // operand words
			const uint32_t* operands;
			uint32_t depth = 0; // of nested branches and loops
			bool in_loop = false;
		};

		struct Symbol
		{
			uint32_t set; // 2: float constants, 3: samplers
			uint32_t first;
			uint32_t count;
		};

		bool is_flow(uint32_t opcode)
		{
			return (opcode >= op_call && opcode <= op_label) || (opcode >= op_rep && opcode <= op_breakc) || opcode == op_breakp;
		}

		bool has_destination(uint32_t opcode)
		{
			return !is_flow(opcode) && opcode != 0 && opcode != op_dcl && opcode != op_def && opcode != op_defi && opcode != op_defb
				&& opcode != op_texkill && opcode != op_setp;
		}

		// The compiler's constant table, a CTAB comment.
		bool read_symbols(const uint8_t* table, size_t size, std::map<std::string, Symbol>& out)
		{
			const auto read32 = [&](size_t at) {
				uint32_t value = 0;
				std::memcpy(&value, table + at, 4);
				return value;
			};
			if (size < 28)
			{
				return false;
			}
			const uint32_t count = read32(12);
			const uint32_t entries = read32(16);
			if (count > 1024 || entries > size || count * 20ull > size - entries)
			{
				return false;
			}
			for (uint32_t i = 0; i < count; ++i)
			{
				const size_t entry = entries + i * 20ull;
				const uint32_t name = read32(entry);
				if (name >= size || std::memchr(table + name, 0, size - name) == nullptr)
				{
					return false;
				}
				const uint32_t set_and_first = read32(entry + 4);
				out[reinterpret_cast<const char*>(table + name)] = {
					set_and_first & 0xFFFF, set_and_first >> 16, read32(entry + 8) & 0xFFFF
				};
			}
			return true;
		}

		// Where a register component got its value: a component of an instruction's result, or
		// a constant. Copies are followed.
		struct Origin
		{
			enum Kind
			{
				unknown,
				instruction,
				constant,
			} kind = unknown;
			size_t index = 0; // instruction, or constant register
			uint32_t component = 0;

			bool operator==(const Origin&) const = default;
		};

		Origin trace(const std::vector<Instruction>& code, size_t before, uint32_t number, uint32_t component)
		{
			if (code[before].in_loop)
			{
				return {};
			}
			bool crossed = false;
			for (size_t i = before; i-- > 0;)
			{
				const Instruction& ins = code[i];
				if (is_flow(ins.opcode))
				{
					crossed = true;
					continue;
				}
				if (!has_destination(ins.opcode) || register_type(ins.operands[0]) != type_temp
					|| register_number(ins.operands[0]) != number || (write_mask(ins.operands[0]) & (1u << component)) == 0)
				{
					continue;
				}
				// A write in a branch that was left again may not have happened.
				if (crossed && ins.depth != 0)
				{
					return {};
				}
				if (ins.opcode == op_mov && ins.length == 2 && source_modifier(ins.operands[1]) == 0
					&& ((ins.operands[0] >> 20) & result_saturate) == 0)
				{
					const uint32_t source = swizzle_of(ins.operands[1], component);
					if (register_type(ins.operands[1]) == type_temp)
					{
						number = register_number(ins.operands[1]);
						component = source;
						continue;
					}
					if (register_type(ins.operands[1]) == type_const)
					{
						return { Origin::constant, register_number(ins.operands[1]), source };
					}
				}
				return { Origin::instruction, i, component };
			}
			return {};
		}

		struct Lookup
		{
			size_t index;       // instruction
			uint32_t cube;      // which of the material's cube maps
			Origin level;       // of the mip level, which encodes roughness
			int32_t reflection; // temporary with the reflection vector, -1 when it is out of reach
		};

		// A reflection vector rotated from tangent to world space: three dot products with the
		// rows of the basis, or a sum of its columns. Box projected ones end in constants.
		bool is_reflection(const std::vector<Instruction>& code, size_t before, uint32_t number)
		{
			for (uint32_t c = 0; c < 3; ++c)
			{
				const Origin axis = trace(code, before, number, c);
				if (axis.kind != Origin::instruction)
				{
					return false;
				}
				const Instruction& ins = code[axis.index];
				if (ins.opcode != op_dp3 && ins.opcode != op_mad)
				{
					return false;
				}
				for (uint32_t k = 1; k < ins.length; ++k)
				{
					const uint32_t type = register_type(ins.operands[k]);
					if (type != type_temp && (type != type_input || ins.opcode != op_mad))
					{
						return false;
					}
				}
			}
			return true;
		}

		int32_t find_reflection(const std::vector<Instruction>& code, size_t lookup, uint32_t coordinate)
		{
			if (is_reflection(code, lookup, coordinate))
			{
				return static_cast<int32_t>(coordinate);
			}
			// With a single cube map the shader blends from the plain to the projected vector.
			const Origin blend = trace(code, lookup, coordinate, 0);
			if (blend.kind != Origin::instruction || code[blend.index].opcode != op_lrp || code[blend.index].length != 4
				|| write_mask(code[blend.index].operands[0]) != 7)
			{
				return -1;
			}
			const uint32_t plain = code[blend.index].operands[3];
			const uint32_t number = register_number(plain);
			if (register_type(plain) != type_temp || source_modifier(plain) != 0 || ((plain >> 16) & 0x3F) != (swizzle_xyzw & 0x3F)
				|| !is_reflection(code, blend.index, number))
			{
				return -1;
			}
			for (uint32_t c = 0; c < 3; ++c)
			{
				if (!(trace(code, lookup, number, c) == trace(code, blend.index, number, c)))
				{
					return -1;
				}
			}
			return static_cast<int32_t>(number);
		}

		class Writer
		{
		public:
			explicit Writer(std::vector<uint32_t>& out) : out_(out) {}

			template <class... Operands>
			void emit(uint32_t opcode, Operands... operands)
			{
				out_.push_back(opcode | (static_cast<uint32_t>(sizeof...(operands)) << 24));
				(out_.push_back(operands), ...);
			}

		private:
			std::vector<uint32_t>& out_;
		};

		struct Shader
		{
			std::vector<Instruction> instructions;
			std::map<std::string, Symbol> symbols;
			size_t end = 0; // of the code, in words
		};

		bool parse(const uint32_t* code, size_t words, Shader& out)
		{
			auto& [instructions, symbols, end] = out;
			if (words < 2 || code[0] != version_ps_3_0)
			{
				return false;
			}
			for (size_t at = 1; at < words;)
			{
				const uint32_t token = code[at];
				if (token == end_token)
				{
					end = at;
					break;
				}
				const uint32_t opcode = token & 0xFFFF;
				const size_t length = opcode == comment_opcode ? (token >> 16) & 0x7FFF : (token >> 24) & 15;
				if (at + 1 + length >= words)
				{
					return false;
				}
				if (opcode == comment_opcode)
				{
					if (length > 1 && std::memcmp(code + at + 1, "CTAB", 4) == 0
						&& !read_symbols(reinterpret_cast<const uint8_t*>(code + at + 2), (length - 1) * 4, symbols))
					{
						return false;
					}
				}
				else
				{
					if (has_destination(opcode) && length == 0)
					{
						return false;
					}
					instructions.push_back({ at, opcode, static_cast<uint32_t>(length), code + at + 1, 0, false });
				}
				at += 1 + length;
			}
			if (end == 0)
			{
				return false;
			}

			uint32_t depth = 0;
			uint32_t loops = 0;
			for (Instruction& ins : instructions)
			{
				switch (ins.opcode)
				{
				case op_loop:
				case op_rep:
					++loops;
					[[fallthrough]];
				case op_if:
				case op_ifc:
					++depth;
					break;
				case op_endloop:
				case op_endrep:
					if (loops == 0)
					{
						return false;
					}
					--loops;
					[[fallthrough]];
				case op_endif:
					if (depth == 0)
					{
						return false;
					}
					--depth;
					break;
				case op_call:
				case op_callnz:
				case op_label:
				case op_ret:
					return false;
				default:
					break;
				}
				ins.depth = depth;
				ins.in_loop = loops != 0;
			}
			return true;
		}

		struct Usage
		{
			uint32_t samplers = 0; // bits
			uint32_t last_temp = 0;
			uint32_t last_const = 0;
			size_t first_code = 0; // instruction after the declarations
			bool more_outputs = false; // than the first color
		};

		Usage find_usage(const Shader& shader)
		{
			Usage usage;
			usage.first_code = shader.instructions.size();
			for (size_t i = 0; i < shader.instructions.size(); ++i)
			{
				const Instruction& ins = shader.instructions[i];
				if (ins.opcode == op_dcl)
				{
					if (ins.length >= 2 && register_type(ins.operands[1]) == type_sampler)
					{
						usage.samplers |= 1u << (register_number(ins.operands[1]) & 15);
					}
					continue;
				}
				if (ins.opcode == op_def)
				{
					usage.last_const = std::max(usage.last_const, register_number(ins.operands[0]));
					continue;
				}
				if (ins.opcode == op_defi || ins.opcode == op_defb)
				{
					continue;
				}
				usage.first_code = std::min(usage.first_code, i);
				for (uint32_t k = 0; k < ins.length; ++k)
				{
					const uint32_t type = register_type(ins.operands[k]);
					if (type == type_temp)
					{
						usage.last_temp = std::max(usage.last_temp, register_number(ins.operands[k]));
					}
					else if (type == type_const)
					{
						usage.last_const = std::max(usage.last_const, register_number(ins.operands[k]));
					}
					else if (type == type_color_out && register_number(ins.operands[k]) != 0)
					{
						usage.more_outputs = true;
					}
				}
			}
			for (const auto& [name, symbol] : shader.symbols)
			{
				if (symbol.set == 2 && symbol.count != 0)
				{
					usage.last_const = std::max(usage.last_const, symbol.first + symbol.count - 1);
				}
			}
			return usage;
		}

		// Drops the color of a patched shader and puts the surface in its place.
		std::vector<uint32_t> keep_surface(const std::vector<uint32_t>& code)
		{
			Shader shader;
			if (!parse(code.data(), code.size(), shader))
			{
				return {};
			}
			std::vector<uint32_t> out;
			size_t copied = 0;
			for (const Instruction& ins : shader.instructions)
			{
				if (!has_destination(ins.opcode) || register_type(ins.operands[0]) != type_color_out)
				{
					continue;
				}
				out.insert(out.end(), code.begin() + copied, code.begin() + ins.at);
				copied = ins.at;
				if (register_number(ins.operands[0]) == 0)
				{
					copied += 1 + ins.length;
				}
				else
				{
					out.push_back(code[ins.at]);
					out.push_back(dst(type_color_out, 0));
					copied += 2;
				}
			}
			out.insert(out.end(), code.begin() + copied, code.end());
			return out;
		}

		// Drops the color of a patched shader, and turns the surface it has before `shaded` into
		// what the game's own reflective materials write: normal and roughness.
		std::vector<uint32_t> keep_normal(const std::vector<uint32_t>& code, size_t shaded, uint32_t surface)
		{
			Shader shader;
			if (!parse(code.data(), code.size(), shader))
			{
				return {};
			}
			const Usage usage = find_usage(shader);
			const uint32_t normal = surface + 1;
			const uint32_t work = surface + 2;
			const auto temp = [](uint32_t number, uint32_t swizzle = swizzle_xyzw, uint32_t modifier = 0) { return src(type_temp, number, swizzle, modifier); };
			const auto constant = [](Constant which, uint32_t swizzle = swizzle_xyzw) { return src(type_const, first_constant + which, swizzle); };

			std::vector<uint32_t> out(code.begin(), code.begin() + shader.instructions[usage.first_code].at);
			Writer writer(out);
			bool declared = false;
			for (size_t i = 0; i < usage.first_code; ++i)
			{
				const Instruction& ins = shader.instructions[i];
				if (ins.opcode == op_dcl && ins.length >= 2 && register_type(ins.operands[1]) == type_misc && register_number(ins.operands[1]) == 0)
				{
					out[ins.at + 2] |= 3u << 16;
					declared = true;
				}
			}
			if (!declared)
			{
				writer.emit(op_dcl, 0x80000000u, dst(type_misc, 0, 3));
			}
			size_t copied = shader.instructions[usage.first_code].at;
			for (size_t i = usage.first_code; i < shader.instructions.size() && shader.instructions[i].at < shaded; ++i)
			{
				const Instruction& ins = shader.instructions[i];
				if (has_destination(ins.opcode) && register_type(ins.operands[0]) == type_color_out)
				{
					out.insert(out.end(), code.begin() + copied, code.begin() + ins.at);
					copied = ins.at + 1 + ins.length;
				}
			}
			out.insert(out.end(), code.begin() + copied, code.begin() + shaded);

			// roughness = (level / 10)^0.8. Too rough ones are left out, and so are pixels without
			// a surface, whose level is above any real one.
			writer.emit(op_mul, dst(type_temp, work, 1), temp(surface, all(3)), constant(constant_numbers, all(2)));
			writer.emit(op_pow, dst(type_temp, normal, 8), temp(work, all(0), modifier_abs), constant(constant_numbers, all(3)));
			writer.emit(op_mad, dst(type_temp, work), temp(normal, all(3)), constant(constant_fade, all(0)), constant(constant_fade, all(1)));
			writer.emit(op_texkill, dst(type_temp, work));

			// The normal is halfway between the reflection and the way back to the camera.
			writer.emit(op_nrm, dst(type_temp, work, 7), temp(surface));
			writer.emit(op_dp3, dst(type_temp, normal, 1), temp(work), constant(constant_view_x));
			writer.emit(op_dp3, dst(type_temp, normal, 2), temp(work), constant(constant_view_y));
			writer.emit(op_dp3, dst(type_temp, normal, 4), temp(work), constant(constant_view_z));
			writer.emit(op_mov, dst(type_temp, work, 3), src(type_misc, 0));
			writer.emit(op_mad, dst(type_temp, work, 3), temp(work), constant(constant_view_pixel), constant(constant_view_pixel, swizzle_zwzw));
			writer.emit(op_mov, dst(type_temp, work, 4), constant(constant_fade, all(1)));
			writer.emit(op_nrm, dst(type_temp, surface, 7), temp(work));
			writer.emit(op_add, dst(type_temp, normal, 7), temp(normal), temp(surface, swizzle_xyzw, modifier_negate));
			writer.emit(op_add, dst(type_temp, normal, 4), temp(normal, all(2)), constant(constant_view_z, all(3)));
			writer.emit(op_nrm, dst(type_temp, work, 7), temp(normal));
			writer.emit(op_mov, dst(type_temp, work, 8), temp(normal, all(3)));
			writer.emit(op_mad, dst(type_temp, work), temp(work), constant(constant_view_x, all(3)), constant(constant_view_x, all(3)));
			writer.emit(op_mov, dst(type_color_out, 0), temp(work));
			out.push_back(end_token);
			return out;
		}

		bool is_scalar(uint32_t token)
		{
			const uint32_t swizzle = (token >> 16) & 0xFF;
			return register_type(token) == type_temp && source_modifier(token) == 0 && swizzle == all(swizzle & 3);
		}

		// What the game's loop over the steps of a ray keeps in which register, as source operands.
		struct Steps
		{
			uint32_t counter = 0;   // of the current step, from 1
			uint32_t limit = 0;     // number of steps
			uint32_t inverse = 0;   // 1 / limit
			uint32_t ray = 0;       // xy: texture coordinates from start to end
			uint32_t depth = 0;     // change of 1 / depth from start to end
			uint32_t start = 0;     // 1 / depth at the start
			uint32_t result = 0;    // register with 0 while searching or 1 for a hit, and where: from, to, thickness
			size_t guard = 0;       // the branch around a step, right after the counting
		};

		bool find_steps(const std::vector<Instruction>& code, size_t loop, size_t end, Steps& out)
		{
			// counter += 1; if (hit is not found and counter <= limit) { t = inverse * counter; ...
			if (loop + 2 >= end || code[loop + 1].opcode != op_add || code[loop + 2].opcode != op_add || !is_scalar(code[loop + 1].operands[1]))
			{
				return false;
			}
			out.counter = code[loop + 1].operands[1];
			const auto same = [](uint32_t a, uint32_t b) { return (a & ~0x0F000000u) == (b & ~0x0F000000u); };
			const auto writes = [](uint32_t destination, uint32_t source) {
				return register_type(destination) == type_temp && register_number(destination) == register_number(source)
					&& write_mask(destination) == 1u << ((source >> 16) & 3);
			};
			const bool swapped = same(code[loop + 2].operands[1], out.counter);
			const uint32_t subtracted = code[loop + 2].operands[swapped ? 1 : 2];
			out.limit = code[loop + 2].operands[swapped ? 2 : 1];
			if (!writes(code[loop + 1].operands[0], out.counter) || !is_scalar(out.limit) || !same(subtracted, out.counter)
				|| source_modifier(subtracted) != modifier_negate)
			{
				return false;
			}
			for (out.guard = loop + 1; out.guard < end && !is_flow(code[out.guard].opcode); ++out.guard)
			{
			}
			size_t i = out.guard + 1;
			if (i + 1 >= end || code[out.guard].opcode != op_ifc || code[i].opcode != op_mul || !is_scalar(code[i].operands[1])
				|| !same(code[i].operands[2], out.counter))
			{
				return false;
			}
			out.inverse = code[i].operands[1];
			const uint32_t t = code[i].operands[0];
			const auto is_t = [&](uint32_t token) { return is_scalar(token) && writes(t, token); };
			for (++i; i < end && !is_flow(code[i].opcode); ++i)
			{
				const Instruction& ins = code[i];
				if (ins.opcode != op_mad)
				{
					continue;
				}
				const uint32_t other = is_t(ins.operands[1]) ? ins.operands[2] : is_t(ins.operands[2]) ? ins.operands[1] : 0;
				if (other == 0 || register_type(other) != type_temp || source_modifier(other) != 0)
				{
					continue;
				}
				if (out.ray == 0 && register_type(ins.operands[3]) == type_input && write_mask(ins.operands[0]) == 3
					&& ((other >> 16) & 15) == (swizzle_xyzw & 15) && ((ins.operands[3] >> 16) & 15) == (swizzle_xyzw & 15))
				{
					out.ray = other;
				}
				else if (out.depth == 0 && is_scalar(other) && is_scalar(ins.operands[3]))
				{
					out.depth = other;
					out.start = ins.operands[3];
				}
			}
			if (out.ray == 0 || out.depth == 0)
			{
				return false;
			}
			// Whether there is a hit yet decides about a step, and its ends start the halvings.
			for (size_t k = loop + 1; k < out.guard; ++k)
			{
				const uint32_t found = code[k].operands[1];
				if (code[k].opcode == op_cmp && register_type(found) == type_temp && source_modifier(found) == modifier_negate
					&& ((found >> 16) & 0xFF) == all(0))
				{
					out.result = register_number(found);
				}
			}
			bool has_ends = false;
			for (size_t k = end; k-- > loop && !is_flow(code[k].opcode);)
			{
				has_ends = has_ends
					|| (code[k].opcode == op_mov && write_mask(code[k].operands[0]) == 3 && register_type(code[k].operands[1]) == type_temp
						&& register_number(code[k].operands[1]) == out.result && ((code[k].operands[1] >> 16) & 15) == 9);
			}
			if (!has_ends)
			{
				return false;
			}
			// All but the counter and the result have to stay the same from step to step.
			for (size_t k = loop + 1; k < end && code[k].depth >= code[loop].depth; ++k)
			{
				if (code[k].opcode == op_endrep && code[k].depth + 1 == code[loop].depth)
				{
					break;
				}
				if (!has_destination(code[k].opcode) || register_type(code[k].operands[0]) != type_temp)
				{
					continue;
				}
				const uint32_t number = register_number(code[k].operands[0]);
				const uint32_t mask = write_mask(code[k].operands[0]);
				for (const uint32_t kept : { out.limit, out.inverse, out.depth, out.start })
				{
					if (number == register_number(kept) && (mask & (1u << ((kept >> 16) & 3))) != 0)
					{
						return false;
					}
				}
				if (number == register_number(out.ray) && (mask & 3) != 0)
				{
					return false;
				}
			}
			return true;
		}

		bool is_scalar_constant(uint32_t token, const std::map<uint32_t, const uint32_t*>& defined, float value)
		{
			const uint32_t swizzle = (token >> 16) & 0xFF;
			if (register_type(token) != type_const || source_modifier(token) != 0 || swizzle != all(swizzle & 3))
			{
				return false;
			}
			const auto found = defined.find(register_number(token));
			return found != defined.end() && std::memcmp(found->second + (swizzle & 3), &value, sizeof(value)) == 0;
		}

		std::map<uint32_t, const uint32_t*> find_defined(const Shader& shader)
		{
			std::map<uint32_t, const uint32_t*> defined;
			for (const Instruction& ins : shader.instructions)
			{
				if (ins.opcode == op_def)
				{
					defined[register_number(ins.operands[0])] = ins.operands + 1;
				}
			}
			return defined;
		}
	}

	Result patch(const uint32_t* code, size_t words, Patched& out)
	{
		Shader shader;
		if (!parse(code, words, shader))
		{
			return Result::unsupported;
		}
		const auto& [instructions, symbols, end] = shader;
		if (symbols.contains("ScreenSpaceReflectionTexture"))
		{
			return Result::already_reflects;
		}

		const auto cube_map = symbols.find("WorldCubeMap");
		const auto bounds = symbols.find("WorldCubeMapBounds");
		if (cube_map == symbols.end() || bounds == symbols.end() || cube_map->second.set != 3 || bounds->second.set != 2)
		{
			return Result::no_cube_map;
		}

		const Usage usage = find_usage(shader);
		if (usage.more_outputs)
		{
			return Result::unsupported;
		}
		const size_t first_code = usage.first_code;
		const std::map<uint32_t, const uint32_t*> defined = find_defined(shader);

		// The mip level is 10 * roughness^1.25.
		const float last_level = 10.0f * std::pow(roughness_limit, 1.25f);
		std::vector<Lookup> lookups;
		for (size_t i = first_code; i < instructions.size(); ++i)
		{
			const Instruction& ins = instructions[i];
			if (ins.opcode != op_texldl || ins.length != 3 || register_type(ins.operands[2]) != type_sampler)
			{
				continue;
			}
			const uint32_t cube = register_number(ins.operands[2]) - cube_map->second.first;
			if (cube >= cube_map->second.count)
			{
				continue;
			}
			const uint32_t coordinate = ins.operands[1];
			if (register_type(ins.operands[0]) != type_temp || (write_mask(ins.operands[0]) & 7) != 7
				|| ((ins.operands[0] >> 20) & result_saturate) != 0 || register_type(coordinate) != type_temp
				|| source_modifier(coordinate) != 0 || ((coordinate >> 16) & 0xFF) != swizzle_xyzw
				|| ((ins.operands[2] >> 16) & 0xFF) != swizzle_xyzw || cube >= bounds->second.count)
			{
				return Result::unsupported;
			}
			Lookup lookup { i, cube, trace(instructions, i, register_number(coordinate), 3), -1 };
			if (lookup.level.kind == Origin::constant)
			{
				const auto value = defined.find(static_cast<uint32_t>(lookup.level.index));
				if (value != defined.end())
				{
					float level = 0.0f;
					std::memcpy(&level, value->second + lookup.level.component, 4);
					if (level >= last_level)
					{
						continue;
					}
				}
			}
			lookup.reflection = find_reflection(instructions, i, register_number(coordinate));
			lookups.push_back(lookup);
		}
		if (lookups.empty())
		{
			return Result::no_cube_map;
		}

		// The interpolated position relative to the camera is what the shader adds the camera
		// position to, or transforms by the view projection matrix.
		int32_t position = -1;
		const auto camera = symbols.find("CameraWorldPos");
		const auto view_projection = symbols.find("ViewProjectionMatrix");
		for (size_t i = first_code; i < instructions.size() && position < 0; ++i)
		{
			const Instruction& ins = instructions[i];
			for (uint32_t k = 1; k < ins.length && position < 0; ++k)
			{
				if (register_type(ins.operands[k]) != type_const)
				{
					continue;
				}
				const uint32_t number = register_number(ins.operands[k]);
				const bool is_camera = camera != symbols.end() && camera->second.set == 2 && ins.opcode == op_add
					&& number == camera->second.first && source_modifier(ins.operands[k]) == 0;
				const bool is_view_projection = view_projection != symbols.end() && view_projection->second.set == 2
					&& number >= view_projection->second.first && number < view_projection->second.first + view_projection->second.count;
				if (!is_camera && !is_view_projection)
				{
					continue;
				}
				for (uint32_t j = 1; j < ins.length; ++j)
				{
					if (register_type(ins.operands[j]) == type_input && source_modifier(ins.operands[j]) == 0)
					{
						position = static_cast<int32_t>(register_number(ins.operands[j]));
					}
				}
			}
		}
		out.from_same_pixel = position < 0;
		// Of the world position the w of 1 is needed too, and the game's vertex shaders always
		// pass it on. The pixel's position may not be declared yet.
		const uint32_t position_type = out.from_same_pixel ? type_misc : type_input;
		const uint32_t position_number = out.from_same_pixel ? 0 : static_cast<uint32_t>(position);
		size_t position_declaration = 0;
		for (size_t i = 0; i < first_code; ++i)
		{
			const Instruction& ins = instructions[i];
			if (ins.opcode == op_dcl && ins.length >= 2 && register_type(ins.operands[1]) == position_type
				&& register_number(ins.operands[1]) == position_number)
			{
				if (position_declaration != 0)
				{
					return Result::no_position;
				}
				position_declaration = ins.at + 2;
			}
		}
		if (position_declaration == 0 && !out.from_same_pixel)
		{
			return Result::no_position;
		}
		if ((usage.samplers & 0xFFFF) == 0xFFFF || usage.last_temp + 3 > 31 || usage.last_const >= first_constant)
		{
			return Result::no_registers;
		}

		uint32_t sampler = 15;
		while ((usage.samplers & (1u << sampler)) != 0)
		{
			--sampler;
		}
		const uint32_t surface = usage.last_temp + 1; // reflection vector * (1 + level), level then depth
		const uint32_t history = usage.last_temp + 2; // color times confidence, confidence
		const uint32_t work = usage.last_temp + 3;    // xyz scratch, w: how much of the history to use
		const auto constant = [](Constant which, uint32_t swizzle = swizzle_xyzw, uint32_t modifier = 0) {
			return src(type_const, first_constant + which, swizzle, modifier);
		};
		const uint32_t position_input = src(position_type, position_number);

		out.code.assign(code, code + instructions[first_code].at);
		Writer writer(out.code);
		if (position_declaration != 0)
		{
			out.code[position_declaration] |= (out.from_same_pixel ? 3u : 15u) << 16;
		}
		else
		{
			writer.emit(op_dcl, 0x80000000u, dst(type_misc, 0, 3));
		}
		writer.emit(op_dcl, 0x90000000u, dst(type_sampler, sampler));

		// ps_3_0 reads at most one constant register per instruction.

		writer.emit(op_mov, dst(type_temp, surface), constant(constant_surface));
		if (out.from_same_pixel)
		{
			writer.emit(op_mov, dst(type_temp, history, 3), position_input);
			writer.emit(op_mad, dst(type_temp, history, 3), src(type_temp, history), constant(constant_screen), constant(constant_screen, swizzle_zwzw));
		}
		else
		{
			// Where this point was on screen when the rays were traced. The sampler's border has
			// no confidence, so points that were off screen, or behind the camera, fall back to
			// the cube map.
			writer.emit(op_dp4, dst(type_temp, history, 1), position_input, constant(constant_history_u));
			writer.emit(op_dp4, dst(type_temp, history, 2), position_input, constant(constant_history_v));
			writer.emit(op_dp4, dst(type_temp, work, 1), position_input, constant(constant_history_w));
			writer.emit(op_rcp, dst(type_temp, work, 2), src(type_temp, work, all(0)));
			writer.emit(op_mul, dst(type_temp, history, 3), src(type_temp, history), src(type_temp, work, all(1)));
			writer.emit(op_cmp, dst(type_temp, history, 3), src(type_temp, work, all(0)), src(type_temp, history), constant(constant_numbers, all(1)));
		}
		writer.emit(op_mov, dst(type_temp, history, 12), constant(constant_numbers, all(0)));
		writer.emit(op_texldl, dst(type_temp, history), src(type_temp, history), src(type_sampler, sampler));
		writer.emit(op_mul, dst(type_temp, history, 7), src(type_temp, history), src(type_temp, history, all(3)));

		size_t copied = instructions[first_code].at;
		size_t next = 0;
		Origin faded_level;
		Origin written_level;
		bool faded = false;
		out.writes_surface = false;
		for (size_t i = first_code; i < instructions.size() && next < lookups.size(); ++i)
		{
			if (is_flow(instructions[i].opcode))
			{
				faded = false;
			}
			const Lookup& lookup = lookups[next];
			if (lookup.index != i)
			{
				continue;
			}
			++next;
			const Instruction& ins = instructions[i];
			out.code.insert(out.code.end(), code + copied, code + ins.at);
			copied = ins.at;

			const uint32_t coordinate = register_number(ins.operands[1]);
			if (!faded || lookup.level.kind == Origin::unknown || !(lookup.level == faded_level))
			{
				// roughness = (level / 10)^0.8
				writer.emit(op_mul, dst(type_temp, work, 1), src(type_temp, coordinate, all(3)), constant(constant_numbers, all(2)));
				writer.emit(op_pow, dst(type_temp, work, 2), src(type_temp, work, all(0), modifier_abs), constant(constant_numbers, all(3)));
				writer.emit(op_mad, dst(type_temp, work, 8, result_saturate), src(type_temp, work, all(1)), constant(constant_fade, all(0)),
					constant(constant_fade, all(1)));
				writer.emit(op_mul, dst(type_temp, work, 8, result_saturate), src(type_temp, work, all(3)), constant(constant_fade, all(3)));
				faded = true;
				faded_level = lookup.level;
			}
			if (lookup.reflection >= 0
				&& (!out.writes_surface || lookup.level.kind == Origin::unknown || !(lookup.level == written_level)))
			{
				writer.emit(op_nrm, dst(type_temp, work, 7), src(type_temp, static_cast<uint32_t>(lookup.reflection)));
				writer.emit(op_mad, dst(type_temp, work, 7), src(type_temp, work), src(type_temp, coordinate, all(3)), src(type_temp, work));
				// Layered materials reflect once per layer. The ray march follows the sharpest
				// one, so surface.w keeps the lowest level until the depth replaces it.
				writer.emit(op_add, dst(type_temp, surface, 8), src(type_temp, surface, all(3)),
					src(type_temp, coordinate, all(3), modifier_negate));
				writer.emit(op_cmp, dst(type_temp, surface, 7), src(type_temp, surface, all(3)), src(type_temp, work), src(type_temp, surface));
				writer.emit(op_min, dst(type_temp, surface, 8), src(type_temp, surface, all(3)), constant(constant_numbers, all(0)));
				writer.emit(op_add, dst(type_temp, surface, 8), src(type_temp, surface, all(3)), src(type_temp, coordinate, all(3)));
				out.writes_surface = true;
				written_level = lookup.level;
			}

			// The game multiplies each lookup by its cube map's brightness, so the history is
			// divided by it first.
			const size_t after = ins.at + 1 + ins.length;
			out.code.insert(out.code.end(), code + copied, code + after);
			copied = after;
			const uint32_t color = register_number(ins.operands[0]);
			writer.emit(op_mov, dst(type_temp, work, 1), src(type_const, bounds->second.first + lookup.cube, all(3), modifier_abs));
			writer.emit(op_max, dst(type_temp, work, 1), src(type_temp, work, all(0)), constant(constant_fade, all(2)));
			writer.emit(op_rcp, dst(type_temp, work, 1), src(type_temp, work, all(0)));
			writer.emit(op_mul, dst(type_temp, work, 7), src(type_temp, history), src(type_temp, work, all(0)));
			writer.emit(op_mad, dst(type_temp, work, 7), src(type_temp, color), src(type_temp, history, all(3), modifier_negate),
				src(type_temp, work));
			writer.emit(op_mad, dst(type_temp, color, 7), src(type_temp, work, all(3)), src(type_temp, work), src(type_temp, color));
		}
		out.code.insert(out.code.end(), code + copied, code + end);
		const size_t shaded = out.code.size();
		if (out.from_same_pixel)
		{
			writer.emit(op_mov, dst(type_temp, surface, 8), constant(constant_numbers, all(0)));
		}
		else
		{
			writer.emit(op_dp4, dst(type_temp, surface, 8), position_input, constant(constant_depth));
		}
		writer.emit(op_mov, dst(type_color_out, 1), src(type_temp, surface));
		out.code.push_back(end_token);
		out.sampler = sampler;
		out.surface_code = out.writes_surface ? keep_surface(out.code) : std::vector<uint32_t> {};
		out.normal_code = out.writes_surface ? keep_normal(out.code, shaded, surface) : std::vector<uint32_t> {};
		return Result::patched;
	}

	namespace
	{
		// Where the march mixes two of the blurred copies of the scene into the color of a hit.
		struct BlurredColor
		{
			size_t mixed = 0;   // the instruction, 0 if there is none
			uint32_t hit = 0;   // xy: texture coordinates
			uint32_t scale = 0; // x: size of the copy, 1 for half the scene's
			uint32_t sharp = 0; // color without blur
			uint32_t limit = 0; // of that color
		};

		bool find_blurred_color(const Shader& shader, uint32_t copies, BlurredColor& out)
		{
			const std::vector<Instruction>& code = shader.instructions;
			size_t lookup = 0;
			while (lookup < code.size() && !(code[lookup].opcode == op_texldl && register_number(code[lookup].operands[2]) == copies))
			{
				++lookup;
			}
			size_t branch = lookup;
			while (branch > 0 && !is_flow(code[branch].opcode))
			{
				--branch;
			}
			if (lookup == code.size() || code[branch].opcode != op_ifc)
			{
				return false;
			}
			size_t mixed = lookup;
			while (mixed < code.size() && !is_flow(code[mixed].opcode) && code[mixed].opcode != op_lrp)
			{
				++mixed;
			}
			if (mixed + 2 >= code.size() || code[mixed].opcode != op_lrp || code[mixed + 1].opcode != op_else || code[mixed + 2].opcode != op_min
				|| register_number(code[mixed + 2].operands[0]) != register_number(code[mixed].operands[0]))
			{
				return false;
			}
			out.mixed = mixed;
			out.sharp = code[mixed + 2].operands[1];
			out.limit = code[mixed + 2].operands[2];
			const uint32_t coordinate = register_number(code[lookup].operands[1]);
			for (size_t i = branch + 1; i < lookup; ++i)
			{
				if (code[i].opcode == op_mov && ((code[i].operands[0] >> 20) & result_saturate) != 0)
				{
					out.hit = code[i].operands[1];
				}
				else if (code[i].opcode == op_mad && register_number(code[i].operands[0]) == coordinate
					&& register_number(code[i].operands[2]) == register_number(code[i].operands[3]))
				{
					out.scale = code[i].operands[2];
				}
			}
			for (const uint32_t source : { out.hit, out.scale, out.sharp })
			{
				if (source == 0 || register_type(source) != type_temp || source_modifier(source) != 0)
				{
					return false;
				}
				for (size_t i = branch + 1; i <= mixed; ++i)
				{
					if (has_destination(code[i].opcode) && register_type(code[i].operands[0]) == type_temp
						&& register_number(code[i].operands[0]) == register_number(source))
					{
						return false;
					}
				}
			}
			return register_type(out.limit) == type_const;
		}
	}

	bool is_march(const uint32_t* code, size_t words)
	{
		Shader shader;
		return parse(code, words, shader) && shader.symbols.contains("ScreenSpaceReflectionHeightParams")
			&& shader.symbols.contains("ScreenSpaceReflectionNormalTexture");
	}

	bool tune_march(const uint32_t* code, size_t words, const Tuning& tuning, March& tuned)
	{
		Shader shader;
		if (!parse(code, words, shader))
		{
			return false;
		}
		const auto& [instructions, symbols, end] = shader;
		const auto normals = symbols.find("ScreenSpaceReflectionNormalTexture");
		const auto scene = symbols.find("SceneColorTexture");
		const Usage usage = find_usage(shader);
		if (normals == symbols.end() || normals->second.set != 3 || scene == symbols.end() || scene->second.set != 3 || usage.more_outputs
			|| usage.last_temp + 1 > 31 || usage.last_const + 5 >= first_constant)
		{
			return false;
		}

		// The loops: over the rays unless there is only one, over the steps of a ray, and over
		// the halvings of the step that hit.
		struct Loop
		{
			size_t index;
			size_t definition; // of its count
			uint32_t count;
			bool outer = false;
		};
		std::vector<Loop> loops;
		for (size_t i = usage.first_code; i < instructions.size(); ++i)
		{
			if (instructions[i].opcode != op_rep || instructions[i].length != 1 || register_type(instructions[i].operands[0]) != type_const_int)
			{
				continue;
			}
			for (size_t k = 0; k < usage.first_code; ++k)
			{
				if (instructions[k].opcode == op_defi && register_number(instructions[k].operands[0]) == register_number(instructions[i].operands[0]))
				{
					loops.push_back({ i, k, instructions[k].operands[1] });
				}
			}
		}
		if (loops.size() == 3)
		{
			loops[0].outer = instructions[loops[0].index].depth < instructions[loops[1].index].depth;
			if (!loops[0].outer || loops[0].count != 2)
			{
				return false;
			}
		}
		else if (loops.size() != 2)
		{
			return false;
		}
		const Loop& march = loops[loops.size() - 2];
		const Loop& refine = loops[loops.size() - 1];
		if (march.count < 16 || refine.count >= 16 || march.definition == refine.definition
			|| instructions[march.index].depth != instructions[refine.index].depth)
		{
			return false;
		}

		const uint32_t surface = usage.last_temp + 1;
		const uint32_t numbers = usage.last_const + 1; // lowest alpha of a reflective surface, steps, 0, 1

		// The number of steps is also what a ray is divided by.
		size_t limit = 0;
		uint32_t limit_operand = 0;
		const std::map<uint32_t, const uint32_t*> defined = find_defined(shader);
		for (size_t i = usage.first_code; i < march.index; ++i)
		{
			for (uint32_t k = 1; instructions[i].opcode == op_min && k < instructions[i].length; ++k)
			{
				if (is_scalar_constant(instructions[i].operands[k], defined, static_cast<float>(march.count)))
				{
					limit = i;
					limit_operand = k;
				}
			}
		}
		size_t depth_read = 0;
		for (size_t i = usage.first_code; i < instructions.size() && depth_read == 0; ++i)
		{
			if (is_flow(instructions[i].opcode))
			{
				break;
			}
			if (instructions[i].opcode == op_texldl && register_number(instructions[i].operands[2]) == scene->second.first)
			{
				depth_read = i;
			}
		}
		if (limit == 0 || depth_read == 0)
		{
			return false;
		}

		const auto buffer = symbols.find("BufferSize");
		Steps steps;
		const auto encoding = symbols.find("MinZ_MaxZRatio");
		const bool extends = tuning.skip_empty || tuning.vary_steps || tuning.pass_behind;
		if (extends
			&& (usage.last_temp + 3 > 31 || (usage.samplers & 0xFFFF) == 0xFFFF || buffer == symbols.end() || buffer->second.set != 2
				|| encoding == symbols.end() || encoding->second.set != 2 || !find_steps(instructions, march.index, refine.index, steps)))
		{
			return false;
		}
		BlurredColor blurred;
		const auto copies = symbols.find("ScreenSpaceReflectionPrefilterTexture");
		if (tuning.sharp_contacts && copies != symbols.end()
			&& (buffer == symbols.end() || buffer->second.set != 2 || !find_blurred_color(shader, copies->second.first, blurred)))
		{
			return false;
		}
		uint32_t tile_sampler = 15;
		while ((usage.samplers & (1u << tile_sampler)) != 0)
		{
			--tile_sampler;
		}
		tuned.scatters = loops[0].outer;
		tuned.tile_sampler = tuning.skip_empty ? static_cast<int32_t>(tile_sampler) : -1;

		// How many steps are tested at once. Larger blocks rarely pass, because the reflective
		// surface itself is in their tiles.
		constexpr float block = 8.0f;
		const uint32_t blocks = numbers + 1; // 1 / block, block - 1, 2 pixels, smallest tile level
		const uint32_t limits = numbers + 2; // block, -1, end of the levels, 0 with some room
		const uint32_t pattern = numbers + 3; // of the noise
		const uint32_t tolerance = numbers + 4; // 1 with some room, 0.5, least 1 / depth
		const uint32_t box = surface;        // xy and zw: corners of the tested stretch; free before the loop
		const uint32_t work = surface + 1;
		const uint32_t kept = surface + 2;   // x: offset of the steps, y: tile level, zw: scratch, z: offset step
		const auto temp = [](uint32_t number, uint32_t swizzle = swizzle_xyzw, uint32_t modifier = 0) { return src(type_temp, number, swizzle, modifier); };
		const auto number = [](uint32_t which, uint32_t swizzle) { return src(type_const, which, swizzle); };

		std::vector<uint32_t>& out = tuned.code;
		out.assign(code, code + 1);
		Writer writer(out);

		// Interleaved gradient noise. Low has no noise texture.
		const auto prepare_steps = [&] {
			const uint32_t position = src(type_input, 0, swizzle_xyxx);
			if (tuning.vary_steps)
			{
				writer.emit(op_mul, dst(type_temp, work, 3), position, src(type_const, buffer->second.first, swizzle_xyxx));
				writer.emit(op_dp2add, dst(type_temp, work, 1), temp(work), number(pattern, swizzle_xyzw), number(pattern, all(2)));
				writer.emit(op_frc, dst(type_temp, work, 1), temp(work, all(0)));
				writer.emit(op_mul, dst(type_temp, work, 1), temp(work, all(0)), number(pattern, all(3)));
				writer.emit(op_frc, dst(type_temp, kept, 1), temp(work, all(0)));
			}
			else
			{
				writer.emit(op_mov, dst(type_temp, kept, 1), number(numbers, all(2)));
			}
			if (tuning.skip_empty)
			{
				// The level whose tiles are as large as the pixels a block of steps covers.
				writer.emit(op_mul, dst(type_temp, work, 3), steps.ray | (modifier_abs << 24), src(type_const, buffer->second.first, swizzle_xyxx));
				writer.emit(op_max, dst(type_temp, work, 1), temp(work, all(0)), temp(work, all(1)));
				writer.emit(op_mul, dst(type_temp, work, 1), temp(work, all(0)), steps.inverse);
				writer.emit(op_mad, dst(type_temp, work, 1), temp(work, all(0)), number(blocks, all(1)), number(blocks, all(2)));
				writer.emit(op_log, dst(type_temp, work, 1), temp(work, all(0)));
				writer.emit(op_frc, dst(type_temp, work, 2), temp(work, all(0), modifier_negate));
				writer.emit(op_add, dst(type_temp, work, 1), temp(work, all(0)), temp(work, all(1)));
				writer.emit(op_add, dst(type_temp, work, 1), temp(work, all(0)), number(blocks, all(3)));
				writer.emit(op_max, dst(type_temp, kept, 2), temp(work, all(0)), number(numbers, all(2)));
			}
		};

		// Before a block of steps: when all of it is nearer than anything around it, only its last
		// step is left to take, which leaves the game's own state as if it had taken all.
		const auto skip_block = [&] {
			const uint32_t counter = dst(type_temp, register_number(steps.counter), 1u << ((steps.counter >> 16) & 3));
			const uint32_t position = src(type_input, 0, swizzle_xyxy);
			writer.emit(op_mul, dst(type_temp, work, 1), steps.counter, number(blocks, all(0)));
			writer.emit(op_frc, dst(type_temp, work, 1), temp(work, all(0)));
			writer.emit(op_add, dst(type_temp, work, 2), temp(kept, all(1), modifier_negate), number(limits, all(2)));
			writer.emit(op_cmp, dst(type_temp, work, 1), temp(work, all(1)), temp(work, all(0)), number(numbers, all(3)));
			writer.emit(op_ifc | compare_less, temp(work, all(0)), number(limits, all(3)));
			// The first and last step, and the least 1 / depth of the ray at them.
			writer.emit(op_add, dst(type_temp, work, 1), steps.counter, number(numbers, all(3)));
			writer.emit(op_add, dst(type_temp, work, 2), steps.counter, number(limits, all(0)));
			writer.emit(op_min, dst(type_temp, work, 2), temp(work, all(1)), steps.limit);
			writer.emit(op_add, dst(type_temp, work, 3), temp(work), temp(kept, all(0), modifier_negate));
			writer.emit(op_mul, dst(type_temp, work, 3), temp(work), steps.inverse);
			writer.emit(op_mad, dst(type_temp, work, 12), temp(work, swizzle_xyxy), steps.depth, steps.start);
			writer.emit(op_min, dst(type_temp, kept, 4), temp(work, all(2)), temp(work, all(3)));
			// Texture coordinates of the corners, a pixel further out.
			const uint32_t ray = (steps.ray & ~0x00FF0000u) | (swizzle_xyxy << 16);
			writer.emit(op_mad, dst(type_temp, box, 12), ray, temp(work, all(1)), position);
			writer.emit(op_mad, dst(type_temp, box, 3), ray, temp(work, all(0)), position);
			writer.emit(op_max, dst(type_temp, work, 3), temp(box), temp(box, swizzle_zwzw));
			writer.emit(op_min, dst(type_temp, work, 12), temp(box, swizzle_xyxy), temp(box));
			writer.emit(op_add, dst(type_temp, work, 3), temp(work), src(type_const, march_tiles, swizzle_zwzw));
			writer.emit(op_add, dst(type_temp, work, 12), temp(work), src(type_const, march_tiles, swizzle_zwzw, modifier_negate));
			writer.emit(op_mul, dst(type_temp, work), temp(work), src(type_const, march_tiles, swizzle_xyxy));
			// The lookups need the level in the same register: right, bottom, left, level.
			writer.emit(op_mov, dst(type_temp, kept, 8), temp(work, all(3)));
			writer.emit(op_mov, dst(type_temp, work, 8), temp(kept, all(1)));
			const uint32_t tiles = src(type_sampler, tile_sampler, all(0));
			writer.emit(op_texldl, dst(type_temp, box, 1), temp(work, 0xF4), tiles);
			writer.emit(op_texldl, dst(type_temp, box, 2), temp(work, 0xF6), tiles);
			writer.emit(op_mov, dst(type_temp, work, 2), temp(kept, all(3)));
			writer.emit(op_texldl, dst(type_temp, box, 4), temp(work, 0xF4), tiles);
			writer.emit(op_texldl, dst(type_temp, box, 8), temp(work, 0xF6), tiles);
			writer.emit(op_max, dst(type_temp, box, 3), temp(box), temp(box, swizzle_zwzw));
			writer.emit(op_max, dst(type_temp, box, 1), temp(box, all(0)), temp(box, all(1)));
			writer.emit(op_mad, dst(type_temp, box, 1), temp(kept, all(2)), number(tolerance, all(0)), temp(box, all(0), modifier_negate));
			writer.emit(op_add, dst(type_temp, box, 2), steps.counter, number(limits, all(0)));
			writer.emit(op_min, dst(type_temp, box, 2), temp(box, all(1)), steps.limit);
			writer.emit(op_add, dst(type_temp, box, 2), temp(box, all(1)), number(limits, all(1)));
			writer.emit(op_max, dst(type_temp, box, 2), temp(box, all(1)), steps.counter);
			writer.emit(op_cmp, counter, temp(box, all(0)), temp(box, all(1)), steps.counter);
			writer.emit(op_endif);
		};

		// After a step that found a hit: the game narrows it down once the search is over, and has
		// no reflection if the ray only went behind an edge. This does the same right away, and
		// lets the search go on in that case.
		const auto check_hit = [&] {
			const uint32_t ends = box;   // x: from, y: to, z: tested, w: encoded depth
			const uint32_t test = work;  // x: scene depth, y: how far behind it, z: how far past the start, w: 1 if behind
			const uint32_t ratio = encoding->second.first;
			const auto test_at = [&](uint32_t where) {
				writer.emit(op_mov, dst(type_temp, test), number(numbers, all(2)));
				writer.emit(op_mad, dst(type_temp, test, 3), steps.ray, temp(ends, all(where)), src(type_input, 0, swizzle_xyxx));
				writer.emit(op_texldl, dst(type_temp, ends, 8), temp(test), src(type_sampler, scene->second.first));
				writer.emit(op_add, dst(type_temp, test, 1), temp(ends, all(3)), src(type_const, ratio, all(1)));
				writer.emit(op_add, dst(type_temp, test, 1), temp(test, all(0)), number(limits, all(1)));
				writer.emit(op_rcp, dst(type_temp, test, 1), temp(test, all(0)));
				writer.emit(op_mul, dst(type_temp, test, 1), temp(test, all(0)), src(type_const, ratio, all(0), modifier_negate));
				writer.emit(op_mad, dst(type_temp, test, 2), steps.depth, temp(ends, all(where)), steps.start);
				writer.emit(op_max, dst(type_temp, test, 2), temp(test, all(1)), number(tolerance, all(2)));
				writer.emit(op_rcp, dst(type_temp, test, 2), temp(test, all(1)));
				writer.emit(op_add, dst(type_temp, test, 2), temp(test, all(1)), temp(test, all(0), modifier_negate));
				writer.emit(op_rcp, dst(type_temp, test, 4), steps.start);
				writer.emit(op_add, dst(type_temp, test, 4), temp(test, all(0)), temp(test, all(2), modifier_negate));
				writer.emit(op_add, dst(type_temp, test, 4), temp(test, all(2)), number(numbers, all(3)));
				writer.emit(op_cmp, dst(type_temp, test, 8), temp(test, all(1), modifier_negate), number(numbers, all(2)), number(numbers, all(3)));
				writer.emit(op_cmp, dst(type_temp, test, 8), temp(test, all(2)), temp(test, all(3)), number(numbers, all(2)));
			};
			writer.emit(op_ifc | compare_equal, temp(steps.result, all(0)), number(numbers, all(3)));
			writer.emit(op_mov, dst(type_temp, ends, 3), temp(steps.result, 0xF9));
			writer.emit(op_rep, instructions[refine.index].operands[0]);
			writer.emit(op_add, dst(type_temp, ends, 4), temp(ends, all(0)), temp(ends, all(1)));
			writer.emit(op_mul, dst(type_temp, ends, 4), temp(ends, all(2)), number(tolerance, all(1)));
			test_at(2);
			writer.emit(op_cmp, dst(type_temp, ends, 1), temp(test, all(3), modifier_negate), temp(ends, all(2)), temp(ends, all(0)));
			writer.emit(op_cmp, dst(type_temp, ends, 2), temp(test, all(3), modifier_negate), temp(ends, all(1)), temp(ends, all(2)));
			writer.emit(op_endrep);
			test_at(1);
			writer.emit(op_add, dst(type_temp, test, 2), temp(test, all(1)), temp(steps.result, all(3), modifier_negate));
			writer.emit(op_cmp, dst(type_temp, test, 8), temp(test, all(1)), number(numbers, all(2)), temp(test, all(3)));
			writer.emit(op_mov, dst(type_temp, steps.result, 1), temp(test, all(3)));
			writer.emit(op_endif);
		};
		size_t march_end = march.index;
		while (march_end < refine.index && !(instructions[march_end].opcode == op_endrep && instructions[march_end].depth + 1 == instructions[march.index].depth))
		{
			++march_end;
		}
		bool skipping = false;
		for (size_t i = 0, copied = 1; i < instructions.size(); ++i)
		{
			const Instruction& ins = instructions[i];
			out.insert(out.end(), code + copied, code + ins.at);
			copied = ins.at + 1 + ins.length;
			if (i == usage.first_code)
			{
				const float values[4] = { 0.25f, static_cast<float>(tuning.steps), 0.0f, 1.0f };
				uint32_t bits[4];
				std::memcpy(bits, values, sizeof(bits));
				writer.emit(op_def, dst(type_const, numbers), bits[0], bits[1], bits[2], bits[3]);
				if (extends)
				{
					const float more[4][4] = {
						{ 1.0f / block, block - 1.0f, 2.0f, -static_cast<float>(first_tile_level) },
						{ block, -1.0f, static_cast<float>(tile_levels) - 0.5f, 0.01f },
						{ 0.06711056f, 0.00583715f, 0.0f, 52.9829189f },
						{ 0.9999f, 0.5f, 0.0001f, 0.0f },
					};
					for (uint32_t k = 0; k < 4; ++k)
					{
						std::memcpy(bits, more[k], sizeof(bits));
						writer.emit(op_def, dst(type_const, blocks + k), bits[0], bits[1], bits[2], bits[3]);
					}
				}
				if (tuning.skip_empty)
				{
					writer.emit(op_dcl, 0x90000000u, dst(type_sampler, tile_sampler));
				}
			}
			// Both loops test the same register first thing in every round, and nothing sets it
			// again once it is false.
			for (const Loop* loop : { &march, &refine })
			{
				size_t guard = loop->index + 1;
				while (guard < instructions.size() && !is_flow(instructions[guard].opcode))
				{
					++guard;
				}
				if ((tuning.skip_unneeded || tuning.skip_empty) && i == guard && ins.opcode == op_ifc && (code[ins.at] & compare_mask) == compare_not_equal
					&& ins.length == 2 && (ins.operands[0] & ~0x0F000000u) == (ins.operands[1] & ~0x0F000000u))
				{
					writer.emit(op_breakc | compare_equal, ins.operands[0], ins.operands[1]);
				}
			}
			if (extends && i == march.index)
			{
				prepare_steps();
			}
			if (tuning.pass_behind && i == march_end)
			{
				check_hit();
			}
			const size_t at = out.size();
			out.insert(out.end(), code + ins.at, code + copied);
			if (tuning.skip_empty && i == march.index)
			{
				skip_block();
			}
			if (tuning.vary_steps && i == steps.guard)
			{
				writer.emit(op_add, dst(type_temp, kept, 4), steps.counter, temp(kept, all(0), modifier_negate));
			}
			if (tuning.vary_steps && i > steps.guard && i < refine.index && ins.in_loop && ins.depth > instructions[march.index].depth && has_destination(ins.opcode))
			{
				for (uint32_t k = 1; k < ins.length; ++k)
				{
					if ((ins.operands[k] & ~0x0F000000u) == steps.counter)
					{
						out[at + 1 + k] = temp(kept, all(2), source_modifier(ins.operands[k]));
					}
				}
			}
			if (tuning.steps != 0 && i == march.definition)
			{
				out[at + 2] = tuning.steps;
			}
			if (tuning.one_ray && loops[0].outer && i == loops[0].definition)
			{
				out[at + 2] = 1;
			}
			if (tuning.steps != 0 && i == limit)
			{
				out[at + 1 + limit_operand] = src(type_const, numbers, all(1));
			}
			// Next to the surface a blurred color contains the surface itself, whose brightness
			// would then grow with every frame. The blur reaches its full width two of its pixels
			// away.
			if (blurred.mixed != 0 && i == blurred.mixed)
			{
				const uint32_t color = register_number(ins.operands[0]);
				writer.emit(op_add, dst(type_temp, surface, 3), blurred.hit, src(type_input, 0, swizzle_xyxx, modifier_negate));
				writer.emit(op_mul, dst(type_temp, surface, 3), temp(surface), src(type_const, buffer->second.first, swizzle_xyxx));
				writer.emit(op_max, dst(type_temp, surface, 8), temp(surface, all(0), modifier_abs), temp(surface, all(1), modifier_abs));
				writer.emit(op_mul, dst(type_temp, surface, 8), temp(surface, all(3)), temp(register_number(blurred.scale), all(swizzle_of(blurred.scale, 0))));
				writer.emit(op_mul, dst(type_temp, surface, 8, result_saturate), temp(surface, all(3)), number(numbers, all(0)));
				writer.emit(op_min, dst(type_temp, surface, 7), blurred.sharp, blurred.limit);
				writer.emit(op_lrp, dst(type_temp, color, 7), temp(surface, all(3)), temp(color), temp(surface));
			}
			// The game follows a ray from every pixel, also where no surface asked for one.
			if (tuning.skip_unneeded && i == depth_read)
			{
				writer.emit(op_texldl, dst(type_temp, surface), ins.operands[1], src(type_sampler, normals->second.first));
				writer.emit(op_ifc | compare_at_least, src(type_temp, surface, all(3)), src(type_const, numbers, all(0)));
				skipping = true;
			}
		}
		if (skipping)
		{
			writer.emit(op_else);
			writer.emit(op_mov, dst(type_color_out, 0), src(type_const, numbers, all(2)));
			writer.emit(op_endif);
		}
		out.push_back(end_token);
		return true;
	}
}
