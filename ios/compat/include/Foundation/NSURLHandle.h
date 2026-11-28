/* Stands in for Foundation/NSURLHandle.h, which the iPhoneOS 27.1 SDK's Foundation/NSURL.h still
 * imports but no longer ships.
 *
 * Without it, every Objective-C file that imports <Foundation/Foundation.h> — host/curl_shim.m
 * (tools/build_ios_restore.sh) and Foundation's own Clang module, which Swift imports — fails with
 * "fatal error: 'Foundation/NSURLHandle.h' file not found". Nothing in Henge uses NSURLHandle, so an
 * empty header is enough. It is found through the include paths added for it in ios/project.yml (both
 * targets), the Makefile's ios-lib rules (tl/ and devices/pvg_metal.m compile Objective-C for iPhoneOS
 * inside the Xcode build), tools/build_ios_restore.sh and ios/scripts/check_display.sh; ios/compat can
 * go once an SDK ships the header again.
 */
