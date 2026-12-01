//
//  SelfTest.h
//  TermiOS
//
//  Unattended self-test mode for automated runs, such as in the iOS Simulator.
//

#import <Foundation/Foundation.h>

// Starts the self-test if, and only if, the app was launched with the
// argument --termios-self-test and Documents/SelfTest/script.sh exists in the
// app's data container. Call once, after the guest has booted and before the
// first terminal session starts. Does nothing otherwise.
void SelfTestStartIfRequested(int bootError);
