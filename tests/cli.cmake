# Runs the real executable: cmake -DUSDPACK=... -DDATA=... -DWORK=... -P cli.cmake
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

function(run expected_code expected_text)
  execute_process(COMMAND "${USDPACK}" ${ARGN}
    RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err)
  if(NOT code EQUAL expected_code OR NOT "${out}${err}" MATCHES "${expected_text}")
    message(FATAL_ERROR "usdpack ${ARGN}\nexited with ${code}, expected ${expected_code} and "
      "'${expected_text}':\n${out}${err}")
  endif()
endfunction()

set(out "${WORK}/nested/höhle.usdc")
run(0 "packed 1 of 2 meshes.*note: 1 relative asset" "${DATA}/scene.usda" -o "${out}")
run(0 "untouched /World/Quad: has faces that are not triangles" -i "${DATA}/scene.usda" -o "${out}")
run(0 "/World/Triangles: 2 triangles" -v -i "${out}" -o "${WORK}/again.usdc")
# OpenUSD writes the oldest .usdc version that can hold a layer. If an update raises that, check
# that orr_cook and other readers still open the output before changing this.
file(READ "${out}" header LIMIT 11 HEX)
if(NOT header STREQUAL "5058522d55534443000800")  # PXR-USDC 0.8.0
  message(FATAL_ERROR "wrote .usdc header ${header}, expected version 0.8.0")
endif()
run(0 "OpenUSD" -v)
run(0 "Usage" -h)
run(1 "Usage" "${DATA}/scene.usda")
run(1 "Unrecognized option -si" -i a -o b.usdc -si 0.5)
run(2 "same file" "${out}" -o "${out}")
run(2 "no such file" missing.usdc -o "${out}")
run(2 ".usdc extension" "${DATA}/scene.usda" -o "${WORK}/a.usda")

file(WRITE "${WORK}/broken.usdc" "nope")
run(2 "cannot read" "${WORK}/broken.usdc" -o "${WORK}/never.usdc")
file(GLOB leftovers "${WORK}/*.tmp.usdc" "${WORK}/nested/*.tmp.usdc" "${WORK}/never.usdc")
if(leftovers)
  message(FATAL_ERROR "left behind ${leftovers}")
endif()
