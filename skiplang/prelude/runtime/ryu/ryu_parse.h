// Copyright 2019 Ulf Adams
//
// The contents of this file may be used under the terms of the Apache License,
// Version 2.0.
//
//    (See accompanying file LICENSE-Apache or copy at
//     http://www.apache.org/licenses/LICENSE-2.0)
//
// Alternatively, the contents of this file may be used under the terms of
// the Boost Software License, Version 1.0.
//    (See accompanying file LICENSE-Boost or copy at
//     https://www.boost.org/LICENSE_1_0.txt)
//
// Unless required by applicable law or agreed to in writing, this software
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.
#ifndef RYU_PARSE_H
#define RYU_PARSE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// String-to-double / string-to-float parsing using Ryu's 17-digit fast path
// with an exact arbitrary-precision decimal fallback in s2d_n / s2d_n_size.

enum Status {
  SUCCESS,
  INPUT_TOO_SHORT,
  INPUT_TOO_LONG,
  MALFORMED_INPUT
};

enum Status s2d_n_size(const char* buffer, const size_t len, double* result);
enum Status s2d_n(const char* buffer, const int len, double* result);
enum Status s2d(const char* buffer, double* result);

enum Status s2f_n(const char* buffer, const int len, float* result);
enum Status s2f(const char* buffer, float* result);

#ifdef __cplusplus
}
#endif

#endif // RYU_PARSE_H