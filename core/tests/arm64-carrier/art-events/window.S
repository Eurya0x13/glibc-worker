// Closed Guest instruction interval. Once progress is visible, only the
// controller's release can take this thread out of the loop. No JNI or libc.
.text
.p2align 2
.global gw_art_window
.hidden gw_art_window
.type gw_art_window,%function
gw_art_window:
  mov x2, #0
.global gw_art_loop_begin
.hidden gw_art_loop_begin
gw_art_loop_begin:
  add x2, x2, #1
  stlr x2, [x0]
  ldar w3, [x1]
  cbz w3, gw_art_loop_begin
.global gw_art_loop_end
.hidden gw_art_loop_end
gw_art_loop_end:
  ret
.size gw_art_window, .-gw_art_window
.section .note.GNU-stack,"",%progbits
