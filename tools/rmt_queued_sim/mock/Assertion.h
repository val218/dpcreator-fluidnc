#pragma once
#include <cstdio>
#include <cstdlib>
#define Assert(c, ...) do { if (!(c)) { printf("ASSERT: " __VA_ARGS__); printf("\n"); exit(2); } } while (0)
