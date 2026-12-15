/*
 * Copyright (c) 1998-2012 Apple Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * NOTICE: This file was modified by SPARTA, Inc. in 2005 to introduce
 * support for mandatory and extensible security protections.  This notice
 * is included in support of clause 2.2 (b) of the Apple Public License,
 * Version 2.0.
 */

#include <pexpert/arm64/board_config.h>

const char * gIOKernelConfigTables =
    "("
#if defined(ARM64_BOARD_CONFIG_MSM8994)
    /* OP2 (from main): the platform expert for our device tree (still N56AP) and the CPU nubs */
    "   {"
    "     'IOClass'         = OP2PlatformExpert;"
    "     'IOProviderClass' = IOPlatformExpertDevice;"
    "     'IONameMatch'     = 'N56AP';"
    "     'IOProbeScore'    = 10000:32;"
    "   },"
    "   {"
    "     'IOClass'         = OP2CPU;"
    "     'IOProviderClass' = IOPlatformDevice;"
    "     'IONameMatch'     = 'arm,cortex-a53';"
    "     'IOProbeScore'    = 10000:32;"
    "   },"
    /* OP2 (from main): the AppleKeyStore stand-in (iokit/Kernel/arm/OP2KeyStore.cpp) */
    "   {"
    "     'IOClass'         = AppleKeyStore;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = AppleKeyStore;"
    "   },"
    /* OP2: the AppleMobileFileIntegrity stand-in (iokit/Kernel/arm/OP2AMFIService.cpp) */
    "   {"
    "     'IOClass'         = AppleMobileFileIntegrity;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = AppleMobileFileIntegrity;"
    "   },"
    /* OP2 (from main): the IOWatchdog stand-in watchdogd checks in with (iokit/Kernel/arm/OP2Watchdog.cpp) */
    "   {"
    "     'IOClass'         = IOWatchdog;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = IOWatchdog;"
    "   },"
    /* OP2: the primary PMU stand-in watchdogd looks up (iokit/Kernel/arm/OP2PMU.cpp) */
    "   {"
    "     'IOClass'         = OP2PMU;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = OP2PMU;"
    "   },"
    /* OP2 (from main, I9 step D1): the IOSurface stand-in (iokit/Kernel/arm/OP2Surface.cpp) */
    "   {"
    "     'IOClass'         = IOCoreSurfaceRoot;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = IOCoreSurfaceRoot;"
    "   },"
    /* OP2 (from main, I9 step D2): the display (iokit/Kernel/arm/OP2Framebuffer.cpp) on the /arm-io/disp0 nub */
    "   {"
    "     'IOClass'         = AppleCLCD;"
    "     'IOProviderClass' = IOPlatformDevice;"
    "     'IONameMatch'     = ('disp0', 'op2,display');"
    "     'IOProbeScore'    = 10000:32;"
    "   },"
    /* OP2 (from main, I9 step D5 first part, 2026-12-04): Home button HID service (iokit/Kernel/arm/OP2Buttons.cpp) */
    "   {"
    "     'IOClass'         = OP2Buttons;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = OP2Buttons;"
    "   },"
    /* OP2 (from main, I9 step D5, 2026-12-05): touch: Synaptics S3320 over BLSP1 QUP2 I2C (iokit/Kernel/arm/OP2I2C.cpp)
     * and the digitizer HID service it posts to (iokit/Kernel/arm/OP2Digitizer.cpp) */
    "   {"
    "     'IOClass'         = OP2Digitizer;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = OP2Digitizer;"
    "   },"
    "   {"
    "     'IOClass'         = OP2I2C;"
    "     'IOProviderClass' = IOPlatformDevice;"
    "     'IONameMatch'     = ('i2c2', 'op2,i2c2');"
    "     'IOProbeScore'    = 10000:32;"
    "   },"
    /* OP2 (from main, I10, 2026-12-05): Adreno 430 GPU driver (iokit/Kernel/arm/OP2GPU.cpp) */
    "   {"
    "     'IOClass'         = OP2GPU;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = OP2GPU;"
    "   },"
    "   {"
    "     'IOClass'         = OP2Battery;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = OP2Battery;"
    "   },"
    /* OP2 (from main, 2026-12-14): QCA6174 Wi-Fi (iokit/Kernel/arm/OP2Wifi.cpp, OP2Ath10k.cpp, bsd/dev/op2_wlan.c).
     * Starts only with boot-arg wifi=1..12 (default off: start() fails and nothing touches the hardware). */
    "   {"
    "     'IOClass'         = OP2Wifi;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = OP2Wifi;"
    "   },"
    /* OP2 (from main, I9 step D3, 2026-12-04): IOSurfaceAccelerator scaler (iokit/Kernel/arm/OP2Scaler.cpp) */
    "   {"
    "     'IOClass'         = AppleM2ScalerCSCDriver;"
    "     'IOProviderClass' = IOResources;"
    "     'IOMatchCategory' = AppleM2ScalerCSCDriver;"
    "   },"
#endif
    "   {"
    "     'IOClass'         = IOPanicPlatform;"
    "     'IOProviderClass' = IOPlatformExpertDevice;"
    "     'IOProbeScore'    = 0:32;"
    "   }"
    ")";
