#pragma once
#include "desktop_profiles.hpp"
#include "settings_widgets.hpp"
namespace xrfg::autonomous {
// Desktop only. True means the selected configuration changed and needs reload.
bool render_desktop_profile_picker(DesktopProfiles&,SettingsWidgetState&,ScopedConfigurationSelection&);
bool render_desktop_profile_picker(DesktopProfiles&,SettingsWidgetState&,ScopedConfigurationSelection&,bool connected,float ui_scale=1.F);
// Full-width scope banner below the desktop header when no game is connected.
void render_desktop_profile_banner(const DesktopProfiles&,bool connected,float width,float& height,float ui_scale=1.F);
}
