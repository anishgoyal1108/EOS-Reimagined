#ifndef EOSR_COMMON_LOG_H
#define EOSR_COMMON_LOG_H

#include <map>
#include <mutex>
#include <string>

#include "eos_logging.h"

#include "common/types.h"

namespace eosr {

// One instance for the process, because EOS_Logging_SetCallback and EOS_Logging_SetLogLevel take no handle.
class logger {
public:
    static logger& instance();

    logger(const logger&) = delete;
    logger& operator=(const logger&) = delete;

    void set_callback(EOS_LogMessageFunc callback);
    void set_level(EOS_ELogCategory category, EOS_ELogLevel level);

    // `category_name` is the UTF-8 label handed to the game as it is.
    void log(EOS_ELogCategory category, EOS_ELogLevel level, const char* category_name,
             const std::string& message);

private:
    logger();

    EOS_ELogLevel threshold_for(EOS_ELogCategory category) const;

    EOS_LogMessageFunc callback_;
    // Default applies to every category; per-category entries override it.
    EOS_ELogLevel default_level_;
    std::map<i32, EOS_ELogLevel> category_levels_;
    mutable std::mutex mutex_;
};

// Convenience for internal diagnostics, all under the core category.
void log_info(const std::string& message);
void log_warn(const std::string& message);
void log_error(const std::string& message);

} // namespace eosr

#endif
