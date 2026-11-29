# ps2x-gs.dll: PCSX2's GS as a library for the runtime. This is not part of the runtime's own build:
# it is built inside a PCSX2 source tree, whose root CMakeLists.txt adds it with
#   if(PS2X_GS_DIR) add_subdirectory("${PS2X_GS_DIR}" ps2x-gs) endif()
# and configured with -DPS2X_GS_DIR=<this folder>. build-ps2x-gs.bat here configures and builds it.
add_library(ps2x-gs SHARED Ps2xGS.cpp)

target_include_directories(ps2x-gs PRIVATE
	"${CMAKE_BINARY_DIR}/common/include"
	"${CMAKE_SOURCE_DIR}"
	"${CMAKE_SOURCE_DIR}/pcsx2"
	"${CMAKE_SOURCE_DIR}/pcsx2-gsrunner"
	"${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(ps2x-gs PRIVATE
	PCSX2_FLAGS
	PCSX2
)

# Merge sprite (an upscaling fix PCSX2's game database turns on for some games, Drakengard among them)
# replaces a draw of equal-size sprites with one sprite over their bounding box, without checking that
# the sprites cover it. Sprites with gaps between them came out as one stretched sprite: two distant
# enemies in Drakengard's flying missions became one block between them. This DLL's PCSX2 build
# compiles GSRendererHW.cpp from a copy in its build folder with that check added
# (merge_sprite_tiling.inc); the PCSX2 tree itself is not changed, so other build folders in it are not
# affected.
set(PS2X_GS_HW_SOURCE "${CMAKE_SOURCE_DIR}/pcsx2/GS/Renderers/HW/GSRendererHW.cpp")
set(PS2X_GS_HW_PATCHED "${CMAKE_CURRENT_BINARY_DIR}/GSRendererHW_ps2x.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
	"${PS2X_GS_HW_SOURCE}" "${CMAKE_CURRENT_SOURCE_DIR}/merge_sprite_tiling.inc")
file(READ "${PS2X_GS_HW_SOURCE}" ps2x_hw)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/merge_sprite_tiling.inc" ps2x_check)
set(ps2x_function "void GSRendererHW::MergeSprite(GSTextureCache::Source* tex)")
set(ps2x_paving "is_paving = is_paving_h || is_paving_v;")
foreach(ps2x_anchor IN ITEMS "${ps2x_function}" "${ps2x_paving}")
	string(FIND "${ps2x_hw}" "${ps2x_anchor}" ps2x_at)
	if(ps2x_at EQUAL -1)
		message(FATAL_ERROR "GSRendererHW.cpp has no \"${ps2x_anchor}\": update the merge sprite check in ${CMAKE_CURRENT_LIST_FILE} for this PCSX2 version.")
	endif()
endforeach()
string(REPLACE "${ps2x_function}" "${ps2x_check}${ps2x_function}" ps2x_hw "${ps2x_hw}")
string(REPLACE "${ps2x_paving}" "is_paving = (is_paving_h || is_paving_v) && Ps2xSpritesTileBoundingBox(v, m_vertex->next, m_context->XYOFFSET.OFX, m_context->XYOFFSET.OFY);" ps2x_hw "${ps2x_hw}")
file(WRITE "${PS2X_GS_HW_PATCHED}.new" "${ps2x_hw}")
configure_file("${PS2X_GS_HW_PATCHED}.new" "${PS2X_GS_HW_PATCHED}" COPYONLY) # rewritten only when it changes

# The GS sources are in PCSX2, or in PCSX2_LTO when the core is built with link-time optimisation.
foreach(ps2x_target IN ITEMS PCSX2 PCSX2_LTO)
	if(TARGET ${ps2x_target})
		get_target_property(ps2x_sources ${ps2x_target} SOURCES)
		list(FIND ps2x_sources "GS/Renderers/HW/GSRendererHW.cpp" ps2x_at)
		if(NOT ps2x_at EQUAL -1)
			list(REMOVE_AT ps2x_sources ${ps2x_at})
			list(INSERT ps2x_sources ${ps2x_at} "${PS2X_GS_HW_PATCHED}")
			set_property(TARGET ${ps2x_target} PROPERTY SOURCES "${ps2x_sources}")
			set(ps2x_replaced TRUE)
		endif()
	endif()
endforeach()
if(NOT ps2x_replaced)
	message(FATAL_ERROR "GSRendererHW.cpp is not among PCSX2's sources: update ${CMAKE_CURRENT_LIST_FILE}.")
endif()
