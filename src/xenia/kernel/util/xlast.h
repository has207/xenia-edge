/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_UTIL_XLAST_H_
#define XENIA_KERNEL_UTIL_XLAST_H_

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "third_party/pugixml/src/pugixml.hpp"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace util {

enum class ProductInformationEntry {
  MaxOfflinePlayers,
  MaxSystemLinkPlayers,
  MaxLivePlayers,
  PublisherString,
  DeveloperString,
  MarketingString,
  GenreTypeString
};

inline const std::map<std::string, ProductInformationEntry>
    product_information_entry_string_to_enum = {
        {"offlinePlayersMax", ProductInformationEntry::MaxOfflinePlayers},
        {"systemLinkPlayersMax", ProductInformationEntry::MaxSystemLinkPlayers},
        {"livePlayersMax", ProductInformationEntry::MaxLivePlayers},
        {"publisherStringId", ProductInformationEntry::PublisherString},
        {"developerStringId", ProductInformationEntry::DeveloperString},
        {"sellTextStringId", ProductInformationEntry::MarketingString},
        {"genreTextStringId", ProductInformationEntry::GenreTypeString},
};

inline const std::map<XLanguage, std::string> language_mapping = {
    {XLanguage::kEnglish, "en-US"},    {XLanguage::kJapanese, "ja-JP"},
    {XLanguage::kGerman, "de-DE"},     {XLanguage::kFrench, "fr-FR"},
    {XLanguage::kSpanish, "es-ES"},    {XLanguage::kItalian, "it-IT"},
    {XLanguage::kKorean, "ko-KR"},     {XLanguage::kTChinese, "zh-CHT"},
    {XLanguage::kPortuguese, "pt-PT"}, {XLanguage::kPolish, "pl-PL"},
    {XLanguage::kRussian, "ru-RU"}};

// A matchmaking query of an XLAST. Its sorts and returns are in their ordinal
// order.
struct MatchmakingQuery {
  enum class Comparison {
    kEqual,
    kNotEqual,
    kLess,
    kLessOrEqual,
    kGreater,
    kGreaterOrEqual,
  };
  // Compares a session attribute with a search parameter or a value.
  struct Filter {
    uint32_t attribute = 0;
    Comparison comparison = Comparison::kEqual;
    // None compares with |value|.
    std::optional<uint32_t> parameter;
    int64_t value = 0;
  };
  enum class Order { kAscending, kDescending, kNear };
  struct Sort {
    uint32_t attribute = 0;
    Order order = Order::kAscending;
    // What a near sort measures the distance to.
    uint32_t parameter = 0;
  };

  uint32_t max_results = 0;
  std::vector<Filter> filters;
  std::vector<Sort> sorts;
  std::vector<uint32_t> returns;
};

// Reads query |id| from the Matchmaking element of an XLAST, none when it has
// no such query or one this can't follow.
std::optional<MatchmakingQuery> ReadMatchmakingQuery(
    const pugi::xml_node& matchmaking, uint32_t id);

class XLast {
 public:
  XLast() = default;
  XLast(const uint8_t* compressed_xml_data, const uint32_t compressed_data_size,
        const uint32_t decompressed_data_size);
  ~XLast() = default;

  std::u16string GetTitleName() const;
  std::map<ProductInformationEntry, uint32_t> GetProductInformationAttributes()
      const;

  std::vector<XLanguage> GetSupportedLanguages() const;
  std::u16string GetLocalizedString(uint32_t string_id,
                                    XLanguage language) const;
  const std::optional<uint32_t> GetPresenceStringId(const uint32_t context_id);
  const std::optional<uint32_t> GetPropertyStringId(const uint32_t property_id);
  const std::u16string GetPresenceRawString(const uint32_t presence_value,
                                            const XLanguage language);
  const std::optional<uint32_t> GetContextStringId(
      const uint32_t context_id, const uint32_t context_value);
  // What the XLAST's authors named context or property |id|. Empty when it
  // declares no such thing.
  std::string GetFriendlyName(uint32_t id) const;
  // The same for stats view |id|.
  std::string GetStatsViewFriendlyName(uint32_t id) const;
  // The same for column |attribute_id| of stats view |view_id|.
  std::string GetStatsColumnFriendlyName(uint32_t view_id,
                                         uint16_t attribute_id) const;
  // The strings of every value of context |context_id|.
  std::vector<uint32_t> GetContextValueStringIds(uint32_t context_id) const;
  std::optional<MatchmakingQuery> GetMatchmakingQuery(uint32_t query_id) const;

  void Dump(std::string file_name) const;

  const bool HasXLast() const { return !xlast_decompressed_xml_.empty(); };

 private:
  std::string GetLocaleStringFromLanguage(XLanguage language) const;
  // Where the values of context |context_id| are, game modes for
  // X_CONTEXT_GAME_MODE.
  std::string ContextValuesPath(uint32_t context_id) const;
  pugi::xml_node FindContextValue(uint32_t context_id, uint32_t value) const;

  std::vector<uint8_t> xlast_decompressed_xml_;
  std::unique_ptr<pugi::xml_document> parsed_xlast_ = nullptr;
  pugi::xml_parse_result parse_result_ = {};
};

}  // namespace util
}  // namespace kernel
}  // namespace xe

#endif
