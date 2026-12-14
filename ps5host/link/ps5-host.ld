/*
 * PIE layout from the open ps5-kit (ps5-pie.ld on the linker search path).
 * libunwind looks up these symbols to walk .eh_frame.
 */
INCLUDE ps5-pie.ld

PROVIDE(__eh_frame_start = ADDR(.eh_frame));
PROVIDE(__eh_frame_end = ADDR(.eh_frame) + SIZEOF(.eh_frame));
PROVIDE(__eh_frame_hdr_start = ADDR(.eh_frame_hdr));
PROVIDE(__eh_frame_hdr_end = ADDR(.eh_frame_hdr) + SIZEOF(.eh_frame_hdr));
