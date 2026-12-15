# Extracts the 2D-to-3D parallax GLSL block shared by shaders/quad.frag and
# shaders/video_quad.frag, verifies both shaders are byte-for-byte identical in
# that block, and writes it to OUT so depth3d_test can compile and compare the
# exact shader math against depth3dReferenceWarp().
#
# Usage:
#   cmake -DQUAD=<path/to/quad.frag> -DVIDEO=<path/to/video_quad.frag> \
#         -DOUT=<path/to/depth3d_shader_parallax.inl> -P ExtractDepth3DShaderParallax.cmake

function(extract_block FILE_PATH OUT_VAR)
    file(READ "${FILE_PATH}" _content)
    string(REPLACE "\r\n" "\n" _content "${_content}")
    string(FIND "${_content}" "// BEGIN_DEPTH3D_PARALLAX\n" _start)
    string(FIND "${_content}" "// END_DEPTH3D_PARALLAX" _end)
    if(_start LESS 0 OR _end LESS 0 OR NOT _end GREATER _start)
        message(FATAL_ERROR "Missing BEGIN_DEPTH3D_PARALLAX / END_DEPTH3D_PARALLAX markers in ${FILE_PATH}")
    endif()
    math(EXPR _body_start "${_start} + 26")
    math(EXPR _body_len "${_end} - ${_body_start}")
    string(SUBSTRING "${_content}" ${_body_start} ${_body_len} _body)
    set(${OUT_VAR} "${_body}" PARENT_SCOPE)
endfunction()

extract_block("${QUAD}" _quad_body)
extract_block("${VIDEO}" _video_body)

if(NOT _quad_body STREQUAL _video_body)
    message(FATAL_ERROR
        "2D-to-3D parallax block diverged between ${QUAD} and ${VIDEO}; keep them identical.")
endif()

get_filename_component(_out_dir "${OUT}" DIRECTORY)
file(MAKE_DIRECTORY "${_out_dir}")
file(WRITE "${OUT}" "// Auto-generated from shaders/quad.frag (verified identical to shaders/video_quad.frag)\n${_quad_body}")
