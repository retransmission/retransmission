// This file Copyright © Retransmission authors and contributors.
// It may be used under the MIT (SPDX: MIT) license.
// License text can be found in the licenses/ folder.

@import Foundation;

#include <libtransmission/variant.h>

tr::Settings sessionSettingsFromDefaults(NSUserDefaults* defaults);

int minutesSinceMidnight(NSDate* date);
