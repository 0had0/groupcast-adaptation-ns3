# scratch/mansouri_dcc_eval/CMakeLists.txt
#
# NR-V2X Mode 2 reproduction of Mansouri, Martinez & Harri (WONS 2019),
# "A First Investigation of Congestion Control for LTE-V2X Mode 4",
# using SUMO/TraCI Krauss mobility and 3GPP TS 38.215/38.214 SL-CBR/SL-CR/DCC.

build_exec(
  EXECNAME mansouri_dcc_eval
  EXECNAME_PREFIX scratch_mansouri_dcc_eval_
  SOURCE_FILES
    mansouri_dcc_eval.cc
  LIBRARIES_TO_LINK
    scratch_common
    "${ns3-libs}"
    "${ns3-contrib-libs}"
  EXECUTABLE_DIRECTORY_PATH ${CMAKE_OUTPUT_DIRECTORY}/scratch/mansouri_dcc_eval/
)
