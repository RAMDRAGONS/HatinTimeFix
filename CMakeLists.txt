cmake_minimum_required(VERSION 3.20)
project(HatinTimeFix LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
	message(FATAL_ERROR "HatinTimeGame.exe is 64-bit: configure for x86_64.")
endif()

set(MINHOOK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook")

add_library(minhook STATIC
	${MINHOOK_DIR}/src/buffer.c
	${MINHOOK_DIR}/src/hook.c
	${MINHOOK_DIR}/src/trampoline.c
	${MINHOOK_DIR}/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC ${MINHOOK_DIR}/include)

# Built as dinput8.dll: the game imports DirectInput8Create statically, so the loader maps
# this DLL before WinMain and the hooks are in place before FEngineLoop::PreInit runs.
add_library(dinput8 SHARED
	src/mod.cpp
	src/proxy.cpp
	src/config.cpp
	src/log.cpp
	src/sigscan.cpp
	src/game.cpp
	src/gpupasses.cpp
	src/hooks.cpp
	src/profiler.cpp
	src/reflectionpatch.cpp
	src/reflectioncapture.cpp
	src/reflections.cpp
	src/screenpass.cpp
	src/occlusion.cpp
	src/dof.cpp
	src/drawdistance.cpp
	src/hudmask.cpp
	src/preload.cpp
	src/modlist.cpp
	src/census.cpp
	src/alloctrack.cpp
	src/vmtrack.cpp
	src/allocator.cpp
	src/texstrip.cpp
	src/sampler.cpp
	src/locfiles.cpp
	src/steamcache.cpp
	src/crashlog.cpp
	src/memcrc.cpp
	src/scriptmodlist.cpp
	src/scriptsort.cpp
	src/objhash.cpp
	src/texshare.cpp
	src/texstream.cpp
	src/cubecapture.cpp
	src/gamepad.cpp
	src/scriptcall.cpp
	src/scriptfocus.cpp
	src/switchprompts.cpp
	src/ultrawide.cpp
	src/usetrace.cpp
	src/dinput8.def
)
set_target_properties(dinput8 PROPERTIES PREFIX "" OUTPUT_NAME "dinput8")
target_link_libraries(dinput8 PRIVATE minhook psapi)
target_compile_definitions(dinput8 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
target_compile_options(dinput8 PRIVATE -Wall -Wextra -Wno-unused-parameter)
# No runtime DLL dependencies next to the game.
target_link_options(dinput8 PRIVATE -static -static-libgcc -static-libstdc++)

# `cmake --install build --prefix "<HatinTime>/Binaries/Win64"` drops the DLL and its ini
# next to HatinTimeGame.exe.
install(TARGETS dinput8 RUNTIME DESTINATION .)
install(FILES mod/HatinTimeFix.ini DESTINATION .)
install(FILES mod/Gamepads/SwitchPro2_XInput.ini DESTINATION ../../HatinTimeGame/Config/Gamepads)

# tbbmalloc.dll replacement: the game's GMalloc calls TBB 3.0's scalable_* functions, which
# this serves from mimalloc. Opt-in: `cmake --install build --component allocator` puts it
# over the game's own tbbmalloc.dll (back that up first).
set(MIMALLOC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mimalloc" CACHE PATH "mimalloc checkout")
if(EXISTS "${MIMALLOC_DIR}/src/static.c")
	add_library(mimalloc STATIC ${MIMALLOC_DIR}/src/static.c)
	target_include_directories(mimalloc PUBLIC ${MIMALLOC_DIR}/include)
	target_compile_definitions(mimalloc PRIVATE MI_WIN_NOREDIRECT=1)
	target_compile_options(mimalloc PRIVATE -Wno-unknown-pragmas -fvisibility=hidden -ftls-model=initial-exec)

	add_library(tbbmalloc SHARED shim/tbbmalloc.c shim/tbbmalloc.def)
	set_target_properties(tbbmalloc PROPERTIES PREFIX "" OUTPUT_NAME "tbbmalloc")
	target_link_libraries(tbbmalloc PRIVATE mimalloc psapi shell32 user32 advapi32 bcrypt)
	target_compile_options(tbbmalloc PRIVATE -Wall -Wextra)
	target_link_options(tbbmalloc PRIVATE -static -static-libgcc)
	install(TARGETS tbbmalloc RUNTIME DESTINATION . COMPONENT allocator EXCLUDE_FROM_ALL)
else()
	message(STATUS "mimalloc not found at ${MIMALLOC_DIR}: tbbmalloc.dll replacement not built")
endif()
