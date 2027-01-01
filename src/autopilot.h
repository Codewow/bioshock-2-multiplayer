#pragma once
#include <string>
#include <vector>
// Autopilot (testing aid), reduced port of the BioShock 1 mod's: the host goes to the objective, guests follow
// it, both fight in god mode and use doors/buttons. See autopilot.cpp. Commands: !ap ...
namespace coop {
void StartAutopilot();            // reads coop.ini [Coop] Autopilot
void UpdateAutopilot(float dt);   // game thread, every frame
bool AutopilotCommand(const char* line);  // "ap ..." commands; false if not one
bool SnapNextToHost(const char* why);  // guest: next to the host, same view
bool AutopilotOn();
void* MakeKeypadMessage(void* proto, void* context, const std::string& code, const std::string& label);  // MessageDoorKeypadUsed
std::string KeypadMessageCode(const void* msg);
std::string KeypadScriptCode(void* sc);
std::vector<std::string> ScriptTriggeredBy(void* sc);  // its TriggeredBy labels  // the code a keypad script tests for ("" if none)  // its Keycode, digits only ("" if none)
bool StressNoTeleport();  // stress test: no leash, snaps, teleports, fall rescue or move-aside
}  // namespace coop
