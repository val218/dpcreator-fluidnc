// dpCREATOR: one line of a G-code file into a buffer of limited size.
//
// Only code has to fit: of a ( ) comment the first characters are kept, and of
// a ; comment what still fits, the rest is left out. A long CAM comment, say
// at a tool change, stopped a job with "Line too long" after Prepare had
// passed it (bench, 31 Dec 2026). The job itself and Prepare use the same
// rule, so they cannot disagree.
#pragma once
#include <cstddef>

struct LineKeep {
    static constexpr size_t COMMENT_END = 160;  // a ( ) comment is kept up to here; the space after it is for code

    size_t len   = 0;
    bool   paren = false;
    bool   semi  = false;

    // Adds c to line[size]; false: code that does not fit. The caller ends the
    // string at line[len], which is always inside the buffer.
    bool add(char* line, size_t size, char c) {
        if (semi) {
            if (len < size - 1) {
                line[len++] = c;
            }
            return true;
        }
        if (paren) {
            paren = c != ')';
            if (paren && len >= COMMENT_END) {
                return true;
            }
        } else if (c == '(') {
            paren = true;
        } else if (c == ';') {
            semi = true;
            if (len >= size - 1) {
                return true;
            }
        }
        if (len >= size - 1) {
            return false;
        }
        line[len++] = c;
        return true;
    }
};
