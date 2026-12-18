#ifndef slic3r_FilamentImport_hpp_
#define slic3r_FilamentImport_hpp_

#ifdef __linux__

namespace Slic3r::GUI {

class GUI_App;

void lock_filament_import_gui_data();
int run_filament_import_headless();

void start_filament_import(GUI_App &app);
void stop_filament_import();
void invalidate_filament_import_session();

} // namespace Slic3r::GUI

#endif
#endif
