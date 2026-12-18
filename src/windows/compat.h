#pragma once
#include <stdint.h>
#include <errno.h>
#ifdef _MSC_VER
typedef intptr_t ssize_t;
#endif
#ifndef SSIZE_MAX
#define SSIZE_MAX INTPTR_MAX
#endif
// Private status codes absent from the Windows C runtime.
#ifndef EKEYEXPIRED
#define EKEYEXPIRED 2001
#endif
#ifndef ESTALE
#define ESTALE 2002
#endif
