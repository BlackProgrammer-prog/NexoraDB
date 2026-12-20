#pragma once
#include "Supervisor.h"
#include <map>
namespace nexora::updater {
int terminal_command(const std::string &, const std::map<std::string, std::string> &);
void publish_status(const Configuration &, Journal &);
} // namespace nexora::updater
