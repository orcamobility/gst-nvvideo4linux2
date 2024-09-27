/* Copyright (c) 2024, NVIDIA CORPORATION.  All rights reserved.
 *
 * NVIDIA Corporation and its licensors retain all intellectual property
 * and proprietary rights in and to this software, related documentation
 * and any modifications thereto.  Any use, reproduction, disclosure or
 * distribution of this software and related documentation without an express
 * license agreement from NVIDIA Corporation is strictly prohibited.
 */

#ifndef _WSL_UTILS_
#define _WSL_UTILS_

#include <stdio.h>
#include <stdbool.h>
#include <ctype.h>
#include <string.h>

/* Function to check if running inside Windows Subsystem For Linux (WSL) */
bool is_running_in_WSL(void);

#endif //_WSL_UTILS_
