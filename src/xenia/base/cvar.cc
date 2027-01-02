/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/cvar.h"
#include <algorithm>
#include <iostream>

#include "third_party/cxxopts/include/cxxopts.hpp"
#include "third_party/tomlplusplus/include/toml++/toml.hpp"

static_assert(TOML_LIB_MAJOR == 3,
              "Update the toml++ inline namespace forward-declared in "
              "xenia/base/toml_fwd.h");

// https://github.com/nemtrif/utfcpp/issues/85
#if defined(_MSVC_LANG) && _MSVC_LANG > __cplusplus
#define UTF_CPP_CPLUSPLUS _MSVC_LANG
#endif
#include "third_party/utfcpp/source/utf8.h"

#include "xenia/base/console.h"
#include "xenia/base/logging.h"
#include "xenia/base/system.h"
#include "xenia/base/utf8.h"

namespace utfcpp = utf8;

using u8_citer = utfcpp::iterator<std::string_view::const_iterator>;

namespace cvar {

cxxopts::Options options("xenia", "Xbox 360 Emulator");
std::map<std::string, ICommandVar*>* CmdVars;
std::map<std::string, IConfigVar*>* ConfigVars;
std::multimap<uint32_t, const IConfigVarUpdate*>* IConfigVarUpdate::updates_;
std::vector<std::string>* config_type_mismatch_warnings = nullptr;

namespace detail {

namespace {

template <typename T>
void AddLaunchOptionOfType(cxxopts::Options* options, const std::string& group,
                           const std::string& name,
                           const std::string& description) {
  options->add_options(group)(name, description, cxxopts::value<T>());
}

template <typename T>
T GetLaunchOptionOfType(cxxopts::ParseResult* result, const std::string& name) {
  return (*result)[name].template as<T>();
}

}  // namespace

#define XE_CVAR_DEFINE_TYPE_HELPERS(type)                                     \
  void AddLaunchOption(cxxopts::Options* options, const std::string& group,   \
                       const std::string& name,                               \
                       const std::string& description, const type*) {         \
    AddLaunchOptionOfType<type>(options, group, name, description);           \
  }                                                                           \
  type GetLaunchOption(cxxopts::ParseResult* result, const std::string& name, \
                       const type*) {                                         \
    return GetLaunchOptionOfType<type>(result, name);                         \
  }                                                                           \
  std::optional<type> GetConfigValue(const toml::node* node, const type*) {   \
    return node->value<type>();                                               \
  }
XE_CVAR_DEFINE_TYPE_HELPERS(bool)
XE_CVAR_DEFINE_TYPE_HELPERS(int32_t)
XE_CVAR_DEFINE_TYPE_HELPERS(uint32_t)
XE_CVAR_DEFINE_TYPE_HELPERS(int64_t)
XE_CVAR_DEFINE_TYPE_HELPERS(uint64_t)
XE_CVAR_DEFINE_TYPE_HELPERS(double)
XE_CVAR_DEFINE_TYPE_HELPERS(std::string)
#undef XE_CVAR_DEFINE_TYPE_HELPERS

// Paths are passed as strings on the command line and in the config.
void AddLaunchOption(cxxopts::Options* options, const std::string& group,
                     const std::string& name, const std::string& description,
                     const std::filesystem::path*) {
  AddLaunchOptionOfType<std::string>(options, group, name, description);
}

std::filesystem::path GetLaunchOption(cxxopts::ParseResult* result,
                                      const std::string& name,
                                      const std::filesystem::path*) {
  return xe::to_path(GetLaunchOptionOfType<std::string>(result, name));
}

std::optional<std::filesystem::path> GetConfigValue(
    const toml::node* node, const std::filesystem::path*) {
  return xe::to_path(
      xe::utf8::fix_path_separators(node->as_string()->value_or("")));
}

}  // namespace detail

// The ungrouped options are the command-line-only ones. With all, every config
// cvar follows by category.
static std::string LaunchOptionsHelp(bool all) {
  std::vector<std::string> groups = {""};
  if (all) {
    std::vector<std::string> categories = options.groups();
    std::erase(categories, "");
    std::ranges::sort(categories);
    groups.insert(groups.end(), categories.begin(), categories.end());
  }
  return options.help(groups);
}

// Prints the text, or shows it in a message box when stdout reaches nobody.
[[noreturn]] static void ShowTextAndExit(xe::SimpleMessageBoxType type,
                                         const std::string& text) {
  if (xe::BeginConsoleOutput()) {
    std::cout << text << std::endl;
    xe::EndConsoleOutput();
  } else {
    xe::ShowSimpleMessageBox(type, text);
  }
  exit(0);
}

void ParseLaunchArguments(int& argc, char**& argv,
                          const std::string_view positional_help,
                          const std::vector<std::string>& positional_options) {
  options.add_options()(
      "help", "Prints the options that can only be set on the command line.")(
      "helpall", "Prints every option.");

  if (!CmdVars) {
    CmdVars = new std::map<std::string, ICommandVar*>();
  }

  if (!ConfigVars) {
    ConfigVars = new std::map<std::string, IConfigVar*>();
  }

  for (auto& it : *CmdVars) {
    auto cmdVar = it.second;
    cmdVar->AddToLaunchOptions(&options);
  }

  for (const auto& it : *ConfigVars) {
    auto configVar = it.second;
    configVar->AddToLaunchOptions(&options);
  }

  try {
    options.positional_help(std::string(positional_help));
    options.parse_positional(positional_options);

    auto result = options.parse(argc, argv);
    if (result.count("help") || result.count("helpall")) {
      ShowTextAndExit(xe::SimpleMessageBoxType::Help,
                      LaunchOptionsHelp(result.count("helpall") != 0));
    }

    for (auto& it : *CmdVars) {
      auto cmdVar = static_cast<ICommandVar*>(it.second);
      if (result.count(cmdVar->name())) {
        cmdVar->LoadFromLaunchOptions(&result);
      }
    }

    for (auto& it : *ConfigVars) {
      auto configVar = static_cast<IConfigVar*>(it.second);
      if (result.count(configVar->name())) {
        configVar->LoadFromLaunchOptions(&result);
      }
    }
  } catch (const cxxopts::exceptions::exception& e) {
    ShowTextAndExit(xe::SimpleMessageBoxType::Error,
                    std::string(e.what()) + "\n" + LaunchOptionsHelp(false));
  }
}

namespace toml_internal {

std::string EscapeBasicString(const std::string_view view) {
  std::string result;
  auto begin = u8_citer(view.cbegin(), view.cbegin(), view.cend());
  auto end = u8_citer(view.cend(), view.cbegin(), view.cend());
  for (auto it = begin; it != end; ++it) {
    auto c = *it;
    if (c == '\b') {
      result += "\\b";
    } else if (c == '\t') {
      result += "\\t";
    } else if (c == '\n') {
      result += "\\n";
    } else if (c == '\f') {
      result += "\\f";
    } else if (c == '\r') {
      result += "\\r";
    } else if (c == '"') {
      result += "\\\"";
    } else if (c == '\\') {
      result += "\\\\";
    } else if (c < 0x20 || c == 0x7F) {
      if (c <= 0xFFFF) {
        result += fmt::format("\\u{:04X}", static_cast<uint32_t>(c));
      } else {
        result += fmt::format("\\u{:08X}", static_cast<uint32_t>(c));
      }
    } else {
      utfcpp::append(static_cast<char32_t>(c), result);
    }
  }
  return result;
}

std::string EscapeMultilineBasicString(const std::string_view view) {
  std::string result;
  int quote_run = 0;
  auto begin = u8_citer(view.cbegin(), view.cbegin(), view.cend());
  auto end = u8_citer(view.cend(), view.cbegin(), view.cend());
  for (auto it = begin; it != end; ++it) {
    auto c = *it;
    if (quote_run > 0) {
      if (c == '"') {
        ++quote_run;
        continue;
      }
      for (int i = 0; i < quote_run; ++i) {
        if ((i % 3) == 2) {
          result += "\\";
        }
        result += "\"";
      }
      quote_run = 0;
    }
    if (c == '\b') {
      result += "\\b";
    } else if (c == '\t' || c == '\n') {
      result += static_cast<uint32_t>(c);
    } else if (c == '\f') {
      result += "\\f";
    } else if (c == '\r') {
      // Silently drop \r.
      // result += c;
    } else if (c == '"') {
      quote_run = 1;
    } else if (c == '\\') {
      result += "\\\\";
    } else if (c < 0x20 || c == 0x7F) {
      if (c <= 0xFFFF) {
        result += fmt::format("\\u{:04X}", static_cast<uint32_t>(c));
      } else {
        result += fmt::format("\\u{:08X}", static_cast<uint32_t>(c));
      }
    } else {
      utfcpp::append(static_cast<char32_t>(c), result);
    }
  }
  for (int i = 0; i < quote_run; ++i) {
    if ((i % 3) == 2) {
      result += "\\";
    }
    result += "\"";
  }
  return result;
}

std::string EscapeString(const std::string_view view) {
  constexpr auto multiline_chars = std::string_view("\r\n");
  constexpr auto escape_chars = std::string_view(
      "\0\b\v\f"
      "\x01\x02\x03\x04\x05\x06\x07\x0E\x0F"
      "\x10\x11\x12\x13\x14\x15\x16\x17\x18\x19\x1A\x1B\x1C\x1D\x1E\x1F"
      "'"
      "\x7F");

  if (xe::utf8::find_any_of(view, multiline_chars) == std::string_view::npos) {
    // single line
    if (xe::utf8::find_any_of(view, escape_chars) == std::string_view::npos) {
      return "'" + std::string(view) + "'";
    } else {
      return "\"" + toml_internal::EscapeBasicString(view) + "\"";
    }
  } else {
    // multi line
    if (xe::utf8::find_any_of(view, escape_chars) == std::string_view::npos &&
        xe::utf8::find_first_of(view, "'''") == std::string_view::npos) {
      return "'''\n" + std::string(view) + "'''";
    } else {
      return "\"\"\"\n" + toml_internal::EscapeMultilineBasicString(view) +
             "\"\"\"";
    }
  }
}

}  // namespace toml_internal

}  // namespace cvar
