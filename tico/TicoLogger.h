/// @file TicoLogger.h
/// @brief Category-filtered logging system with file output on Switch
#pragma once
#if defined(WOPLAY_HOST) || defined(WOPLAY_TICO)
extern "C" bool woplay_core_log_enabled(int);
extern "C" void woplay_core_log(int,const char*,const char*);
#endif
#include <cstdarg>
#include <cstdio>
#include <string>
#include <unordered_map>

#ifdef __SWITCH__
#include <sys/stat.h>
#endif

/// @brief Singleton logger with per-category filtering and log levels
class Logger {
public:
  /// @brief Log severity levels
  enum class Level { Debug, Info, Warning, Error };

  /// @brief Flags to control log output behavior
  enum Flags : uint32_t {
    None = 0,
    SwitchOnly = 1 << 0
  };

  static Logger &Instance() {
    static Logger instance;
    return instance;
  }

  /// @brief Enable or disable a logging category at runtime
  void EnableCategory(const std::string &category, bool enabled = true) {
    m_categoryStates[category] = enabled;
  }

  void DisableCategory(const std::string &category) {
    m_categoryStates[category] = false;
  }

  bool IsCategoryEnabled(const std::string &category) const {
    auto it = m_categoryStates.find(category);
    if (it != m_categoryStates.end()) {
      return it->second;
    }
    return true;
  }

  void Log(Level level, const char *category, uint32_t flags,
           const char *format, ...) {
#if defined(DISABLE_LOGGING) && !defined(WOPLAY_HOST) && !defined(WOPLAY_TICO)
    return;
#endif
    if (flags & SwitchOnly) {
#ifndef __SWITCH__
      return; // Skip if not on Switch
#endif
    }

    if (!IsCategoryEnabled(category)) {
      return;
    }

#if defined(WOPLAY_HOST) || defined(WOPLAY_TICO)
    int severity=static_cast<int>(level)+1;
    if(!woplay_core_log_enabled(severity))return;
    char message[4096]{};
    va_list args;
    va_start(args,format);
    vsnprintf(message,sizeof(message),format,args);
    va_end(args);
    woplay_core_log(severity,category,message);
#elif defined(__SWITCH__)
    if (!m_file) {
      mkdir("sdmc:/tico", 0777);
      mkdir("sdmc:/tico/debug", 0777);
      m_file = fopen("sdmc:/tico/debug/mgba.txt", "a");
    }
    if (!m_file)
      return;

    fprintf(m_file, "[%s][%s] ", LevelToString(level), category);

    va_list args;
    va_start(args, format);
    vfprintf(m_file, format, args);
    va_end(args);

    fprintf(m_file, "\n");
    fflush(m_file);
#else
    printf("[%s][%s] ", LevelToString(level), category);

    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);

    printf("\n");
#endif
  }

  /// @brief Set minimum log level threshold
  void SetMinLevel(Level level) { m_minLevel = level; }

  void ResetLogFile() {
#ifdef __SWITCH__
    if (m_file) {
      fflush(m_file);
      fclose(m_file);
      m_file = nullptr;
    }
#endif
  }

  void CloseLogFile() { ResetLogFile(); }

  bool ShouldLog(Level level) const {
#if defined(DISABLE_LOGGING) && !defined(WOPLAY_HOST) && !defined(WOPLAY_TICO)
    return false;
#endif
    return static_cast<int>(level) >= static_cast<int>(m_minLevel);
  }

  ~Logger() {
    ResetLogFile();
  }

private:
  Logger() : m_minLevel(Level::Debug) {
#ifdef __SWITCH__
    m_file = nullptr;
#endif
    InitializeCategories();
  }

  void InitializeCategories() {
#ifdef _DEBUG
    m_categoryStates["EGL"] = true;
    m_categoryStates["CORE"] = true;
    m_categoryStates["RENDER"] = false;
    m_categoryStates["INPUT"] = true;
    m_categoryStates["AUDIO"] = true;
    m_categoryStates["LOADER"] = true;
    m_categoryStates["EMULATOR"] = true;
    m_categoryStates["HOME"] = true;
#else
    m_categoryStates["EGL"] = true;
    m_categoryStates["CORE"] = true;
    m_categoryStates["RENDER"] = false;
    m_categoryStates["INPUT"] = false;
    m_categoryStates["AUDIO"] = false;
    m_categoryStates["LOADER"] = true;
    m_categoryStates["EMULATOR"] = true;
    m_categoryStates["HOME"] = true;
#endif
  }

  const char *LevelToString(Level level) const {
    switch (level) {
    case Level::Debug:
      return "DEBUG";
    case Level::Info:
      return "INFO";
    case Level::Warning:
      return "WARN";
    case Level::Error:
      return "ERROR";
    default:
      return "UNKNOWN";
    }
  }

  std::unordered_map<std::string, bool> m_categoryStates;
  Level m_minLevel;

#ifdef __SWITCH__
  FILE *m_file;
#endif
};

/// @name Log macros
/// @brief Convenience macros with category filtering
/// @{
#if defined(DISABLE_LOGGING) && !defined(WOPLAY_HOST) && !defined(WOPLAY_TICO)
#define LOG_DEBUG(cat, ...)                                                    \
  do {                                                                         \
  } while (0)
#define LOG_INFO(cat, ...)                                                     \
  do {                                                                         \
  } while (0)
#define LOG_WARN(cat, ...)                                                     \
  do {                                                                         \
  } while (0)
#define LOG_ERROR(cat, ...)                                                    \
  do {                                                                         \
  } while (0)
#define LOG_DEBUG_FLAGS(flags, cat, ...)                                       \
  do {                                                                         \
  } while (0)
#define LOG_INFO_FLAGS(flags, cat, ...)                                        \
  do {                                                                         \
  } while (0)
#define LOG_WARN_FLAGS(flags, cat, ...)                                        \
  do {                                                                         \
  } while (0)
#define LOG_ERROR_FLAGS(flags, cat, ...)                                       \
  do {                                                                         \
  } while (0)
#else
#define LOG_DEBUG(cat, ...)                                                    \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Debug)) {                  \
      Logger::Instance().Log(Logger::Level::Debug, cat, Logger::None,          \
                             __VA_ARGS__);                                     \
    }                                                                          \
  } while (0)

#define LOG_INFO(cat, ...)                                                     \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Info)) {                   \
      Logger::Instance().Log(Logger::Level::Info, cat, Logger::None,           \
                             __VA_ARGS__);                                     \
    }                                                                          \
  } while (0)

#define LOG_WARN(cat, ...)                                                     \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Warning)) {                \
      Logger::Instance().Log(Logger::Level::Warning, cat, Logger::None,        \
                             __VA_ARGS__);                                     \
    }                                                                          \
  } while (0)

#define LOG_ERROR(cat, ...)                                                    \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Error)) {                  \
      Logger::Instance().Log(Logger::Level::Error, cat, Logger::None,          \
                             __VA_ARGS__);                                     \
    }                                                                          \
  } while (0)

/// @name Flag-aware log macros
#define LOG_DEBUG_FLAGS(flags, cat, ...)                                       \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Debug)) {                  \
      Logger::Instance().Log(Logger::Level::Debug, cat, flags, __VA_ARGS__);   \
    }                                                                          \
  } while (0)

#define LOG_INFO_FLAGS(flags, cat, ...)                                        \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Info)) {                   \
      Logger::Instance().Log(Logger::Level::Info, cat, flags, __VA_ARGS__);    \
    }                                                                          \
  } while (0)

#define LOG_WARN_FLAGS(flags, cat, ...)                                        \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Warning)) {                \
      Logger::Instance().Log(Logger::Level::Warning, cat, flags, __VA_ARGS__); \
    }                                                                          \
  } while (0)

#define LOG_ERROR_FLAGS(flags, cat, ...)                                       \
  do {                                                                         \
    if (Logger::Instance().IsCategoryEnabled(cat) &&                           \
        Logger::Instance().ShouldLog(Logger::Level::Error)) {                  \
      Logger::Instance().Log(Logger::Level::Error, cat, flags, __VA_ARGS__);   \
    }                                                                          \
  } while (0)
#endif

/// @name Category-specific shorthand macros
#define LOG_EGL(...) LOG_DEBUG("EGL", __VA_ARGS__)
#define LOG_CORE(...) LOG_DEBUG("CORE", __VA_ARGS__)
#define LOG_RENDER(...) LOG_DEBUG("RENDER", __VA_ARGS__)
#define LOG_INPUT(...) LOG_DEBUG("INPUT", __VA_ARGS__)
#define LOG_AUDIO(...) LOG_DEBUG("AUDIO", __VA_ARGS__)
