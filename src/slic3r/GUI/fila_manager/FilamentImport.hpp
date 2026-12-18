#ifndef slic3r_FilamentImport_hpp_
#define slic3r_FilamentImport_hpp_

#include <map>
#include <string>

namespace Slic3r {
class AppConfig;
namespace GUI {

std::map<std::string, std::string> studio_http_headers(const AppConfig *config, std::string language);

#ifdef __linux__

class GUI_App;

void lock_filament_import_gui_data();
int run_filament_import_headless();

void start_filament_import(GUI_App &app);
void stop_filament_import();
void invalidate_filament_import_session();

#endif

} // namespace GUI
} // namespace Slic3r
#endif
