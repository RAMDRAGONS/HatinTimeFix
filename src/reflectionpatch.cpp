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
			op_lrp = 18,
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
			op_setp = 94,
			op_texldl = 95,
			op_breakp = 96,
		};

		enum RegisterType : uint32_t
		{
			type_temp = 0,
			type_input = 1,
			type_const = 2,
			type_color_out = 8,
			type_sampler = 10,
		};

		constexpr uint32_t swizzle_xyzw = 0xE4;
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
	}

	Result patch(const uint32_t* code, size_t words, Patched& out)
	{
		if (words < 2 || code[0] != version_ps_3_0)
		{
			return Result::unsupported;
		}

		std::vector<Instruction> instructions;
		std::map<std::string, Symbol> symbols;
		size_t end = 0;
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
				return Result::unsupported;
			}
			if (opcode == comment_opcode)
			{
				if (length > 1 && std::memcmp(code + at + 1, "CTAB", 4) == 0
					&& !read_symbols(reinterpret_cast<const uint8_t*>(code + at + 2), (length - 1) * 4, symbols))
				{
					return Result::unsupported;
				}
			}
			else
			{
				if (has_destination(opcode) && length == 0)
				{
					return Result::unsupported;
				}
				instructions.push_back({ at, opcode, static_cast<uint32_t>(length), code + at + 1, 0, false });
			}
			at += 1 + length;
		}
		if (end == 0)
		{
			return Result::unsupported;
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
					return Result::unsupported;
				}
				--loops;
				[[fallthrough]];
			case op_endif:
				if (depth == 0)
				{
					return Result::unsupported;
				}
				--depth;
				break;
			case op_call:
			case op_callnz:
			case op_label:
			case op_ret:
				return Result::unsupported;
			default:
				break;
			}
			ins.depth = depth;
			ins.in_loop = loops != 0;
		}

		const auto cube_map = symbols.find("WorldCubeMap");
		const auto bounds = symbols.find("WorldCubeMapBounds");
		if (cube_map == symbols.end() || bounds == symbols.end() || cube_map->second.set != 3 || bounds->second.set != 2)
		{
			return Result::no_cube_map;
		}

		uint32_t used_samplers = 0;
		uint32_t last_temp = 0;
		uint32_t last_const = 0;
		size_t first_code = instructions.size();
		std::map<uint32_t, const uint32_t*> defined; // def constants' values
		for (size_t i = 0; i < instructions.size(); ++i)
		{
			const Instruction& ins = instructions[i];
			if (ins.opcode == op_dcl)
			{
				if (ins.length >= 2 && register_type(ins.operands[1]) == type_sampler)
				{
					used_samplers |= 1u << (register_number(ins.operands[1]) & 15);
				}
				continue;
			}
			if (ins.opcode == op_def)
			{
				defined[register_number(ins.operands[0])] = ins.operands + 1;
				last_const = std::max(last_const, register_number(ins.operands[0]));
				continue;
			}
			if (ins.opcode == op_defi || ins.opcode == op_defb)
			{
				continue;
			}
			first_code = std::min(first_code, i);
			for (uint32_t k = 0; k < ins.length; ++k)
			{
				const uint32_t type = register_type(ins.operands[k]);
				if (type == type_temp)
				{
					last_temp = std::max(last_temp, register_number(ins.operands[k]));
				}
				else if (type == type_const)
				{
					last_const = std::max(last_const, register_number(ins.operands[k]));
				}
				else if (type == type_color_out && register_number(ins.operands[k]) != 0)
				{
					return Result::unsupported;
				}
			}
		}
		for (const auto& [name, symbol] : symbols)
		{
			if (symbol.set == 2 && symbol.count != 0)
			{
				last_const = std::max(last_const, symbol.first + symbol.count - 1);
			}
		}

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
		if (position < 0)
		{
			return Result::no_position;
		}
		// The w of 1 is needed too, and the game's vertex shaders always pass it on.
		size_t position_declaration = 0;
		for (size_t i = 0; i < first_code; ++i)
		{
			const Instruction& ins = instructions[i];
			if (ins.opcode == op_dcl && ins.length >= 2 && register_type(ins.operands[1]) == type_input
				&& register_number(ins.operands[1]) == static_cast<uint32_t>(position))
			{
				if (position_declaration != 0)
				{
					return Result::no_position;
				}
				position_declaration = ins.at + 2;
			}
		}
		if (position_declaration == 0)
		{
			return Result::no_position;
		}
		if ((used_samplers & 0xFFFF) == 0xFFFF || last_temp + 3 > 31 || last_const >= first_constant)
		{
			return Result::no_registers;
		}

		uint32_t sampler = 15;
		while ((used_samplers & (1u << sampler)) != 0)
		{
			--sampler;
		}
		const uint32_t surface = last_temp + 1; // reflection vector * (1 + level), level then depth
		const uint32_t history = last_temp + 2; // color times confidence, confidence
		const uint32_t work = last_temp + 3;    // xyz scratch, w: how much of the history to use
		const auto constant = [](Constant which, uint32_t swizzle = swizzle_xyzw, uint32_t modifier = 0) {
			return src(type_const, first_constant + which, swizzle, modifier);
		};
		const uint32_t position_input = src(type_input, static_cast<uint32_t>(position));

		out.code.assign(code, code + instructions[first_code].at);
		out.code[position_declaration] |= 15u << 16;
		Writer writer(out.code);
		writer.emit(op_dcl, 0x90000000u, dst(type_sampler, sampler));

		// ps_3_0 reads at most one constant register per instruction.

		// Where this point was on screen last frame. The sampler's border has no confidence, so
		// points that were off screen, or behind the camera, fall back to the cube map.
		writer.emit(op_mov, dst(type_temp, surface), constant(constant_surface));
		writer.emit(op_dp4, dst(type_temp, history, 1), position_input, constant(constant_history_u));
		writer.emit(op_dp4, dst(type_temp, history, 2), position_input, constant(constant_history_v));
		writer.emit(op_dp4, dst(type_temp, work, 1), position_input, constant(constant_history_w));
		writer.emit(op_rcp, dst(type_temp, work, 2), src(type_temp, work, all(0)));
		writer.emit(op_mul, dst(type_temp, history, 3), src(type_temp, history), src(type_temp, work, all(1)));
		writer.emit(op_cmp, dst(type_temp, history, 3), src(type_temp, work, all(0)), src(type_temp, history), constant(constant_numbers, all(1)));
		writer.emit(op_mov, dst(type_temp, history, 12), constant(constant_numbers, all(0)));
		writer.emit(op_texldl, dst(type_temp, history), src(type_temp, history), src(type_sampler, sampler));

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
		writer.emit(op_dp4, dst(type_temp, surface, 8), position_input, constant(constant_depth));
		writer.emit(op_mov, dst(type_color_out, 1), src(type_temp, surface));
		out.code.push_back(end_token);
		out.sampler = sampler;
		return Result::patched;
	}
}
