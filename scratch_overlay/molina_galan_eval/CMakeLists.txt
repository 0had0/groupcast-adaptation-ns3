# scratch/molina_galan_eval/CMakeLists.txt
#
# Template CMakeLists — replace SIMNAME with the new simulation directory name.

build_exec(
  EXECNAME molina_galan_eval
  EXECNAME_PREFIX scratch_molina_galan_eval_
  SOURCE_FILES
    molina_galan_eval.cc
  LIBRARIES_TO_LINK
    scratch_common
    "${ns3-libs}"
    "${ns3-contrib-libs}"
  EXECUTABLE_DIRECTORY_PATH ${CMAKE_OUTPUT_DIRECTORY}/scratch/molina_galan_eval/
)
