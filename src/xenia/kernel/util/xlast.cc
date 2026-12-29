/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Xenia Canary. All rights reserved.                          *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/util/xlast.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <utility>

#include "third_party/zlib-ng/zlib-ng.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"

namespace xe {
namespace kernel {
namespace util {

namespace {

// XLASTs write ids in hex and counts in decimal.
uint64_t ReadNumber(const pugi::xml_attribute& attribute) {
  return std::strtoull(attribute.value(), nullptr, 0);
}

std::optional<MatchmakingQuery::Comparison> ReadComparison(
    std::string_view op) {
  using Comparison = MatchmakingQuery::Comparison;
  if (op == "==") {
    return Comparison::kEqual;
  }
  if (op == "!=") {
    return Comparison::kNotEqual;
  }
  if (op == "<") {
    return Comparison::kLess;
  }
  if (op == "<=") {
    return Comparison::kLessOrEqual;
  }
  if (op == ">") {
    return Comparison::kGreater;
  }
  if (op == ">=") {
    return Comparison::kGreaterOrEqual;
  }
  return std::nullopt;
}

std::string StatsViewPath(uint32_t id) {
  return fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/StatsViews/StatsView[@id = "
      "\"{}\"]",
      id);
}

}  // namespace

std::optional<MatchmakingQuery> ReadMatchmakingQuery(
    const pugi::xml_node& matchmaking, uint32_t id) {
  pugi::xml_node node;
  for (const auto& query : matchmaking.child("Queries").children("Query")) {
    if (ReadNumber(query.attribute("id")) == id) {
      node = query;
      break;
    }
  }
  if (!node) {
    return std::nullopt;
  }
  MatchmakingQuery query;
  query.max_results = uint32_t(ReadNumber(node.attribute("maxResults")));
  for (const auto& entry : node.child("Filters").children("Filter")) {
    MatchmakingQuery::Filter filter;
    filter.attribute = uint32_t(ReadNumber(entry.attribute("left")));
    const auto comparison = ReadComparison(entry.attribute("op").value());
    if (!comparison) {
      return std::nullopt;
    }
    filter.comparison = *comparison;
    const uint64_t right = ReadNumber(entry.attribute("right"));
    const std::string_view right_type = entry.attribute("rightType").value();
    if (right_type == "Parameter") {
      filter.parameter = uint32_t(right);
    } else if (right_type == "ContextValue") {
      filter.value = int64_t(right);
    } else if (right_type == "Constant") {
      bool found = false;
      for (const auto& constant :
           matchmaking.child("Constants").children("Constant")) {
        if (ReadNumber(constant.attribute("id")) == right) {
          filter.value =
              std::strtoll(constant.attribute("value").value(), nullptr, 0);
          found = true;
          break;
        }
      }
      if (!found) {
        return std::nullopt;
      }
    } else {
      return std::nullopt;
    }
    query.filters.push_back(filter);
  }

  std::vector<std::pair<uint64_t, MatchmakingQuery::Sort>> sorts;
  for (const auto& entry :
       node.child("SortOperations").children("SortOperation")) {
    MatchmakingQuery::Sort sort;
    sort.attribute = uint32_t(ReadNumber(entry.attribute("id")));
    const std::string_view type = entry.attribute("type").value();
    if (type == "Ascending") {
      sort.order = MatchmakingQuery::Order::kAscending;
    } else if (type == "Descending") {
      sort.order = MatchmakingQuery::Order::kDescending;
    } else if (type == "Near") {
      sort.order = MatchmakingQuery::Order::kNear;
    } else {
      return std::nullopt;
    }
    sort.parameter = uint32_t(ReadNumber(entry.attribute("distanceid")));
    sorts.emplace_back(ReadNumber(entry.attribute("ordinal")), sort);
  }
  std::ranges::stable_sort(sorts, {}, &decltype(sorts)::value_type::first);
  for (const auto& [ordinal, sort] : sorts) {
    query.sorts.push_back(sort);
  }

  std::vector<std::pair<uint64_t, uint32_t>> returns;
  for (const auto& entry : node.child("Returns").children("Return")) {
    returns.emplace_back(ReadNumber(entry.attribute("ordinal")),
                         uint32_t(ReadNumber(entry.attribute("id"))));
  }
  std::ranges::stable_sort(returns, {}, &decltype(returns)::value_type::first);
  for (const auto& [ordinal, id] : returns) {
    query.returns.push_back(id);
  }
  return query;
}

XLast::XLast(const uint8_t* compressed_xml_data,
             const uint32_t compressed_data_size,
             const uint32_t decompressed_data_size) {
  if (!compressed_data_size || !decompressed_data_size) {
    XELOGW("XLast: Current title don't have any XLast XML data!");
    return;
  }

  parsed_xlast_ = std::make_unique<pugi::xml_document>();
  xlast_decompressed_xml_.resize(decompressed_data_size);

  zng_stream stream;
  stream.zalloc = Z_NULL;
  stream.zfree = Z_NULL;
  stream.opaque = Z_NULL;
  stream.avail_in = 0;
  stream.next_in = Z_NULL;

  int ret = zng_inflateInit2(
      &stream, 16 + MAX_WBITS);  // 16 + MAX_WBITS enables gzip decoding
  if (ret != Z_OK) {
    XELOGE("XLast: Error during Zlib stream init");
    return;
  }

  stream.avail_in = compressed_data_size;
  stream.next_in =
      reinterpret_cast<Bytef*>(const_cast<uint8_t*>(compressed_xml_data));
  stream.avail_out = decompressed_data_size;
  stream.next_out = reinterpret_cast<Bytef*>(xlast_decompressed_xml_.data());

  ret = zng_inflate(&stream, Z_NO_FLUSH);
  if (ret == Z_STREAM_ERROR) {
    XELOGE("XLast: Error during XLast decompression");
    zng_inflateEnd(&stream);
    return;
  }
  zng_inflateEnd(&stream);

  parse_result_ = parsed_xlast_->load_buffer(xlast_decompressed_xml_.data(),
                                             xlast_decompressed_xml_.size());
}

std::u16string XLast::GetTitleName() const {
  std::string xpath = "/XboxLiveSubmissionProject/GameConfigProject";

  if (!HasXLast()) {
    return std::u16string();
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return std::u16string();
  }

  return xe::to_utf16(node.node().attribute("titleName").value());
}

std::map<ProductInformationEntry, uint32_t>
XLast::GetProductInformationAttributes() const {
  std::map<ProductInformationEntry, uint32_t> attributes;

  std::string xpath =
      "/XboxLiveSubmissionProject/GameConfigProject/ProductInformation";

  if (!HasXLast()) {
    return attributes;
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return attributes;
  }

  const auto node_attributes = node.node().attributes();
  for (const auto& attribute : node_attributes) {
    const auto entry =
        product_information_entry_string_to_enum.find(attribute.name());
    if (entry == product_information_entry_string_to_enum.cend()) {
      XELOGW("GetProductInformationAttributes: Missing attribute: {}",
             attribute.name());
      continue;
    }

    std::string attribute_value = std::string(attribute.value());
    if (attribute_value.empty()) {
      XELOGW(
          "GetProductInformationAttributes: Attribute: {} Contains no value!",
          attribute.name());
      continue;
    }

    attributes.emplace(entry->second,
                       xe::string_util::from_string<uint32_t>(attribute_value));
  }

  return attributes;
}

std::vector<XLanguage> XLast::GetSupportedLanguages() const {
  std::vector<XLanguage> languages;

  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/LocalizedStrings");

  if (!HasXLast()) {
    return languages;
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return languages;
  }

  const auto locale = node.node().children("SupportedLocale");
  for (auto itr = locale.begin(); itr != locale.end(); itr++) {
    const std::string locale_name = itr->attribute("locale").value();

    for (const auto& language : language_mapping) {
      if (language.second == locale_name) {
        languages.push_back(language.first);
      }
    }
  }

  return languages;
}

std::u16string XLast::GetLocalizedString(uint32_t string_id,
                                         XLanguage language) const {
  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/LocalizedStrings/"
      "LocalizedString[@id = \"{}\"]",
      string_id);

  if (!HasXLast()) {
    return std::u16string();
  }

  const pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());
  if (!node) {
    return std::u16string();
  }

  const std::string locale_name = GetLocaleStringFromLanguage(language);
  const pugi::xml_node locale_node =
      node.node().find_child_by_attribute("locale", locale_name.c_str());

  if (!locale_node) {
    return std::u16string();
  }

  return xe::to_utf16(locale_node.child_value());
}

const std::optional<uint32_t> XLast::GetPresenceStringId(
    const uint32_t context_id) {
  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/Presence/"
      "PresenceMode[@contextValue = \"{}\"]",
      context_id);

  std::optional<uint32_t> id = std::nullopt;

  if (!HasXLast()) {
    return id;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());

  if (node) {
    const auto string_id = node.node().attribute("stringId").value();
    id = xe::string_util::from_string<uint32_t>(string_id);
  }

  return id;
}

const std::optional<uint32_t> XLast::GetPropertyStringId(
    const uint32_t property_id) {
  std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/Properties/Property[@id = "
      "\"0x{:08X}\"]",
      property_id);

  std::optional<uint32_t> value = std::nullopt;

  if (!HasXLast()) {
    return value;
  }

  pugi::xpath_node node = parsed_xlast_->select_node(xpath.c_str());

  if (node) {
    const auto string_id_value = node.node().attribute("stringId").value();
    value = xe::string_util::from_string<uint32_t>(string_id_value);
  }

  return value;
}

const std::u16string XLast::GetPresenceRawString(const uint32_t presence_value,
                                                 const XLanguage language) {
  const std::optional<uint32_t> presence_string_id =
      GetPresenceStringId(presence_value);

  std::u16string raw_presence = u"";

  if (presence_string_id.has_value()) {
    raw_presence = GetLocalizedString(presence_string_id.value(), language);
  }

  return raw_presence;
}

const std::optional<uint32_t> XLast::GetContextStringId(
    const uint32_t context_id, const uint32_t context_value) {
  const pugi::xml_node node = FindContextValue(context_id, context_value);
  if (!node) {
    return std::nullopt;
  }
  return xe::string_util::from_string<uint32_t>(
      node.attribute("stringId").value());
}

std::string XLast::GetFriendlyName(uint32_t id) const {
  if (!HasXLast()) {
    return {};
  }
  const std::string xpath = fmt::format(
      "/XboxLiveSubmissionProject/GameConfigProject/*[self::Contexts or "
      "self::Properties]/*[@id = \"0x{:08X}\"]",
      id);
  return parsed_xlast_->select_node(xpath.c_str())
      .node()
      .attribute("friendlyName")
      .value();
}

std::string XLast::GetStatsViewFriendlyName(uint32_t id) const {
  if (!HasXLast()) {
    return {};
  }
  return parsed_xlast_->select_node(StatsViewPath(id).c_str())
      .node()
      .attribute("friendlyName")
      .value();
}

std::string XLast::GetStatsColumnFriendlyName(uint32_t view_id,
                                              uint16_t attribute_id) const {
  if (!HasXLast()) {
    return {};
  }
  const std::string xpath =
      fmt::format("{}/Columns/Field[@attributeId = \"{}\"]",
                  StatsViewPath(view_id), attribute_id);
  return parsed_xlast_->select_node(xpath.c_str())
      .node()
      .attribute("friendlyName")
      .value();
}

std::vector<uint32_t> XLast::GetContextValueStringIds(
    uint32_t context_id) const {
  std::vector<uint32_t> string_ids;
  if (!HasXLast()) {
    return string_ids;
  }
  const std::string xpath = ContextValuesPath(context_id);
  for (const pugi::xpath_node& node :
       parsed_xlast_->select_nodes(xpath.c_str())) {
    string_ids.push_back(xe::string_util::from_string<uint32_t>(
        node.node().attribute("stringId").value()));
  }
  return string_ids;
}

std::string XLast::ContextValuesPath(uint32_t context_id) const {
  // Game modes are X_CONTEXT_GAME_MODE's values.
  return context_id == 0x0000800B
             ? std::string(
                   "/XboxLiveSubmissionProject/GameConfigProject/GameModes/"
                   "GameMode")
             : fmt::format(
                   "/XboxLiveSubmissionProject/GameConfigProject/Contexts/"
                   "Context[@id = \"0x{:08X}\"]/ContextValue",
                   context_id);
}

pugi::xml_node XLast::FindContextValue(uint32_t context_id,
                                       uint32_t value) const {
  if (!HasXLast()) {
    return {};
  }
  const std::string xpath =
      fmt::format("{}[@value = \"{}\"]", ContextValuesPath(context_id), value);
  return parsed_xlast_->select_node(xpath.c_str()).node();
}

std::optional<MatchmakingQuery> XLast::GetMatchmakingQuery(
    const uint32_t query_id) const {
  if (!HasXLast()) {
    return std::nullopt;
  }
  const pugi::xpath_node node = parsed_xlast_->select_node(
      "/XboxLiveSubmissionProject/GameConfigProject/Matchmaking");
  if (!node) {
    return std::nullopt;
  }
  return ReadMatchmakingQuery(node.node(), query_id);
}

void XLast::Dump(std::string file_name) const {
  if (!HasXLast()) {
    return;
  }

  if (file_name.empty()) {
    file_name = xe::to_utf8(GetTitleName());
  }

  FILE* outfile =
      xe::filesystem::OpenFile(fmt::format("{}.xml", file_name).c_str(), "ab");
  if (!outfile) {
    return;
  }

  fwrite(xlast_decompressed_xml_.data(), 1, xlast_decompressed_xml_.size(),
         outfile);
  fclose(outfile);
}

std::string XLast::GetLocaleStringFromLanguage(XLanguage language) const {
  const auto value = language_mapping.find(language);
  if (value != language_mapping.cend()) {
    return value->second;
  }

  return language_mapping.at(XLanguage::kEnglish);
}

}  // namespace util
}  // namespace kernel
}  // namespace xe
