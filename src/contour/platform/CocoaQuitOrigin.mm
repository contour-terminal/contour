// SPDX-License-Identifier: Apache-2.0
#include <contour/platform/QuitOrigin.hpp>

#ifdef __APPLE__

    #import <Carbon/Carbon.h>
    #import <Foundation/Foundation.h>

namespace contour::platform
{

QuitOrigin currentQuitOrigin()
{
    // Only a quit that ends the login session carries a reason; "Quit All" is the user's, and the menu's and
    // the Dock's Quit carry none.
    NSAppleEventDescriptor* const event = [[NSAppleEventManager sharedAppleEventManager] currentAppleEvent];
    if (event == nil || [event eventClass] != kCoreEventClass || [event eventID] != kAEQuitApplication)
        return QuitOrigin::User;
    NSAppleEventDescriptor* const reason = [event attributeDescriptorForKeyword:kAEQuitReason];
    if (reason == nil || [reason typeCodeValue] == kAEQuitAll || [reason enumCodeValue] == kAEQuitAll)
        return QuitOrigin::User;
    return QuitOrigin::System;
}

} // namespace contour::platform

#endif
