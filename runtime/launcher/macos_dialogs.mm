#import <Cocoa/Cocoa.h>

#include "macos_dialogs.h"

namespace bp::launcher {

static void ensure_nsapp_ready() {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp activateIgnoringOtherApps:YES];
}

std::string prompt_for_game_dir() {
    @autoreleasepool {
        ensure_nsapp_ready();

        NSAlert* intro = [[NSAlert alloc] init];
        intro.alertStyle = NSAlertStyleInformational;
        intro.messageText = @"Select Burnout Paradise Game Folder";
        intro.informativeText =
            @"Could not locate BurnoutParadise.exe automatically.\n\n"
            @"Please select your Burnout Paradise: The Ultimate Box PC installation folder "
            @"(containing BurnoutParadise.exe, SOUND, VEHICLES, GUIAPT, etc.). Your selection will be remembered.";
        [intro addButtonWithTitle:@"Choose Folder…"];
        [intro addButtonWithTitle:@"Quit"];
        if ([intro runModal] != NSAlertFirstButtonReturn) {
            return {};
        }

        NSOpenPanel* panel = [NSOpenPanel openPanel];
        panel.title = @"Select Burnout Paradise: The Ultimate Box PC Folder";
        panel.prompt = @"Select Game Folder";
        panel.canChooseFiles = NO;
        panel.canChooseDirectories = YES;
        panel.allowsMultipleSelection = NO;
        panel.canCreateDirectories = NO;

        if ([panel runModal] == NSModalResponseOK && panel.URL != nil) {
            const char* p = panel.URL.path.UTF8String;
            if (p && p[0] != '\0') return std::string(p);
        }
        return {};
    }
}

void show_error_dialog(const std::string& title, const std::string& message) {
    @autoreleasepool {
        ensure_nsapp_ready();
        NSAlert* alert = [[NSAlert alloc] init];
        alert.alertStyle = NSAlertStyleCritical;
        alert.messageText = [NSString stringWithUTF8String:title.c_str()];
        alert.informativeText = [NSString stringWithUTF8String:message.c_str()];
        [alert addButtonWithTitle:@"OK"];
        [alert runModal];
    }
}

}  // namespace bp::launcher
