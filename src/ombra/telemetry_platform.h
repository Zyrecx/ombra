// What telemetry.cpp shares with telemetry_win.cpp and telemetry_linux.cpp; only they include this.
#pragma once

#include <string>

namespace ombra::telemetry_detail {

double UptimeSeconds();  // since this process started; 0 when it can't be asked. Per system.

std::string Format(const char* fmt, ...);  // cut at 255 bytes
std::string CsvField(const std::string& s);
std::string Timestamp();
void        WriteSampleRow(const std::string& row);  // to today's samples file

}  // namespace ombra::telemetry_detail
