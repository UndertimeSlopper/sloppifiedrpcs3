#!/bin/sh
# Builds and runs motion_estimation_test.cpp (DESIGN.md D27). Needs glslangValidator, a C++17 compiler and the
# Vulkan loader. Without a GPU, Mesa's lavapipe works: VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json
set -e

here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

shader() {
	# Strip the raw string literal wrapper and prepend what vk_dlss_inputs.cpp prepends
	{ echo '#version 450'; [ -n "$2" ] && echo "#define $2 1"; sed '1s/^R"(//; $s/^)"$//' "$1"; } > "$out/$3.comp"
	glslangValidator -V -o "$out/$3.spv" "$out/$3.comp" > /dev/null
}

for pass in LUMA REDUCE SEARCH MEDIAN UPSAMPLE; do
	shader "$here/../shaders/motion_estimation.glsl" "PASS_$pass" "me_$pass"
done
shader "$here/../shaders/scene_depth.glsl" "" depth

${CXX:-c++} -O2 -std=c++17 -o "$out/motion_estimation_test" "$here/motion_estimation_test.cpp" -lvulkan
"$out/motion_estimation_test" "$out"
