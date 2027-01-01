# The subtitle editor is the Mod Kit's Subtitles tab now (tools/mod_kit). This
# keeps the old build command working: it builds the kit (mod_kit).
#   mod_kit --port_subtitles     opens it on the port's own subtitles
cmake_minimum_required(VERSION 3.25)
project(subtitle_editor LANGUAGES C CXX)
add_subdirectory(../mod_kit ${CMAKE_CURRENT_BINARY_DIR}/mod_kit)
