/* Copy code and its PC-relative constants together. No external references. */
SECTIONS {
  .nos_blob : ALIGN(16) {
    nos_begin = .;
    *blob.cpp.o(.text .text.* .rodata .rodata.*)
    nos_end = .;
  }
} INSERT BEFORE .text;
