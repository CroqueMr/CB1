# Exercise the fallback and subgroup transports without the external film corpus.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
file(GLOB lavapipe "/usr/share/vulkan/icd.d/lvp_icd*.json")
if(NOT lavapipe)
  message(FATAL_ERROR "CB1_TEST_QUAD requires the Mesa Lavapipe ICD")
endif()
list(JOIN lavapipe ":" lavapipe)
set(software "LIBGL_ALWAYS_SOFTWARE=1;EGL_PLATFORM=surfaceless")
set(quad "${software};GALLIUM_DRIVER=zink;MESA_LOADER_DRIVER_OVERRIDE=zink;VK_ICD_FILENAMES=${lavapipe};CB1_REQUIRE_QUAD=1")

foreach(name task3_native metadata_transport enhanced_metadata enhanced_ai_plan
             reference_transfer reference_sampler profile5_standard p5_adaptive_images resolution_contract
             creative_cm4_images enhanced_dv_images master_reference master_ipt_gpu gui_quad gui_admission hdr10_fit_packed)
  add_executable(${name} ${name}.c)
  target_link_libraries(${name} PRIVATE dvbridge_core)
endforeach()
target_link_libraries(master_ipt_gpu PRIVATE ${CMAKE_DL_LIBS})
target_link_options(master_reference PRIVATE -Wl,--wrap=pl_render_image_cb1_active_rows)
target_link_options(creative_cm4_images PRIVATE -Wl,--wrap=pl_shader_color_map)
target_link_options(hdr10_fit_packed PRIVATE -Wl,--wrap=pl_render_image)

set(software "${software};GALLIUM_DRIVER=llvmpipe")
function(transport_test backend name)
  add_test(NAME ${backend}_${name} COMMAND ${ARGN})
  set_tests_properties(${backend}_${name} PROPERTIES ENVIRONMENT "${${backend}}")
endfunction()

foreach(name task3_native metadata_transport enhanced_metadata enhanced_ai_plan
             reference_transfer reference_sampler profile5_standard)
  transport_test(software ${name} ${name})
endforeach()
transport_test(software ipt_identity master_ipt_gpu 0)
foreach(mode rows paired capabilities spatial transport)
  transport_test(software master_${mode} master_reference --case ${mode} --implementation master)
endforeach()
set(oracle "${CMAKE_CURRENT_SOURCE_DIR}/reference")
transport_test(software master_oracle "${Python3_EXECUTABLE}" -m unittest discover
              -s "${oracle}" -p test_dovi_master_reference.py)
transport_test(software enhanced_ai_reference "${Python3_EXECUTABLE}" "${oracle}/run_enhanced_pixel.py"
              "$<TARGET_FILE:enhanced_ai_plan>" --ai)
transport_test(software cm4_oracle_reference "${Python3_EXECUTABLE}" "${oracle}/run_cm4_images.py"
              "$<TARGET_FILE:creative_cm4_images>")
transport_test(software enhanced_dv_gpu_images "${Python3_EXECUTABLE}" "${oracle}/run_metadata_first_images.py"
              "$<TARGET_FILE:enhanced_dv_images>")

# A missing subgroup must fail these tests rather than silently exercise RGB.
transport_test(quad admission gui_admission)
transport_test(quad hdr10_fit hdr10_fit_packed)
transport_test(quad profile5 profile5_standard)
transport_test(quad gui_master gui_quad stress)
transport_test(quad gui_standard gui_quad stress standard)
transport_test(quad spatial master_reference --case spatial --implementation master)
transport_test(quad native_zoom master_reference --case native-zoom --implementation master)
transport_test(quad paired master_reference --case paired --implementation master)
foreach(path software quad)
  transport_test(${path} 1080 resolution_contract --case standard)
  transport_test(${path} p5_adaptive_overrange p5_adaptive_images --overrange)
  transport_test(${path} fel_adaptive_black_l1 p5_adaptive_images --fel-black)
  transport_test(${path} adaptive_2160 resolution_contract --case adaptive)
  transport_test(${path} gui_2160 resolution_contract --case standard)
  transport_test(${path} placed_fel resolution_contract --case standard)
endforeach()
set_property(TEST software_1080 quad_1080 APPEND PROPERTY ENVIRONMENT CB1_TEST_FULL1080=1)
set_property(TEST software_adaptive_2160 quad_adaptive_2160 APPEND PROPERTY ENVIRONMENT CB1_TEST_FULL2160=1)
set_property(TEST quad_adaptive_2160 APPEND PROPERTY ENVIRONMENT CB1_TEST_FLIP=1)
set_property(TEST software_gui_2160 quad_gui_2160 APPEND PROPERTY ENVIRONMENT
  CB1_TEST_FULL2160=1 CB1_TEST_OVERLAY_PQ=1 CB1_TEST_PAIR_GUI=1 CB1_TEST_PAIR_SDR=1 CB1_TEST_GUI_EQUAL=1)
set_property(TEST software_placed_fel quad_placed_fel APPEND PROPERTY ENVIRONMENT
  CB1_TEST_DIRECT_PLACEMENT=1 CB1_TEST_PLACED=1 CB1_TEST_ODD_Y=1 CB1_TEST_FLIP=1 CB1_TEST_PAIR_FEL=1)
