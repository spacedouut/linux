// SPDX-License-Identifier: GPL-2.0-only
#version 450

layout(location = 0) out vec4 out_color;

const vec4 palette[6] = vec4[6](
	vec4(1.0, 0.0, 0.0, 1.0),
	vec4(0.0, 1.0, 0.0, 1.0),
	vec4(0.0, 0.0, 1.0, 1.0),
	vec4(1.0, 1.0, 0.0, 1.0),
	vec4(1.0, 0.0, 1.0, 1.0),
	vec4(0.0, 1.0, 1.0, 1.0)
);

void main()
{
	ivec2 pixel = ivec2(gl_FragCoord.xy);
	int column = pixel.x / 11;
	int row = pixel.y / 9;
	int index = (column * 3 + row * 5 + column * row) % 6;
	out_color = palette[index];
}
