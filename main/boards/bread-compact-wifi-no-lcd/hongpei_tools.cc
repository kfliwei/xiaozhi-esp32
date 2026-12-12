#include "hongpei_tools.h"

#include "board.h"
#include "config.h"
#include "mcp_server.h"

#include <cJSON.h>
#include <esp_log.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr const char* TAG = "HongpeiTools";
constexpr size_t kMaxResponseBytes = 48 * 1024;

struct ApiResponse {
    cJSON* json = nullptr;
    std::string error;
};

void DeleteJson(cJSON* json) {
    if (json != nullptr) {
        cJSON_Delete(json);
    }
}

using JsonPtr = std::unique_ptr<cJSON, decltype(&DeleteJson)>;

std::string GetString(cJSON* object, const char* key) {
    auto value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (cJSON_IsString(value) && value->valuestring != nullptr) {
        return value->valuestring;
    }
    return "";
}

double GetNumber(cJSON* object, const char* key) {
    auto value = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsNumber(value) ? value->valuedouble : 0;
}

void AddString(cJSON* object, const char* key, const std::string& value) {
    cJSON_AddStringToObject(object, key, value.c_str());
}

void AddNumber(cJSON* object, const char* key, double value) {
    cJSON_AddNumberToObject(object, key, value);
}

cJSON* ErrorResult(const std::string& message) {
    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", false);
    AddString(result, "error", message);
    return result;
}

std::string UrlEncode(const std::string& value) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size() * 3);
    for (uint8_t c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded.push_back(static_cast<char>(c));
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[c >> 4]);
            encoded.push_back(kHex[c & 0x0F]);
        }
    }
    return encoded;
}

ApiResponse GetJson(const std::string& path) {
    std::string base_url = HONGPEI_BASE_URL;
    while (!base_url.empty() && base_url.back() == '/') {
        base_url.pop_back();
    }

    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    http->SetTimeout(4000);
    const std::string url = base_url + path;
    ESP_LOGI(TAG, "GET %s", path.c_str());

    if (!http->Open("GET", url)) {
        ESP_LOGW(TAG, "Connection failed: %s, error=0x%x", path.c_str(), http->GetLastError());
        return {nullptr, "无法连接兔宝厨房服务，请确认树莓派已开机且与小智在同一网络。"};
    }

    const int status = http->GetStatusCode();
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d for %s", status, path.c_str());
        http->Close();
        if (status == 404) {
            return {nullptr, "没有找到对应的兔宝菜谱或资源。"};
        }
        return {nullptr, "兔宝厨房服务暂时不可用（HTTP " + std::to_string(status) + "）。"};
    }

    const size_t body_length = http->GetBodyLength();
    if (body_length != 0 && body_length != static_cast<size_t>(-1) &&
        body_length > kMaxResponseBytes) {
        http->Close();
        ESP_LOGW(TAG, "Response too large: %u bytes", static_cast<unsigned>(body_length));
        return {nullptr, "兔宝返回的菜谱数据过大，已停止读取。"};
    }

    std::string body = http->ReadAll();
    http->Close();
    if (body.size() > kMaxResponseBytes) {
        ESP_LOGW(TAG, "Response exceeded limit: %u bytes", static_cast<unsigned>(body.size()));
        return {nullptr, "兔宝返回的菜谱数据过大，已停止读取。"};
    }

    cJSON* json = cJSON_ParseWithLength(body.c_str(), body.size());
    if (json == nullptr) {
        ESP_LOGW(TAG, "Invalid JSON for %s, body=%u bytes", path.c_str(),
                 static_cast<unsigned>(body.size()));
        return {nullptr, "兔宝返回的数据无法解析。"};
    }
    return {json, ""};
}

void AddIngredients(cJSON* step, cJSON* output) {
    cJSON* ingredients = cJSON_GetObjectItemCaseSensitive(step, "ingredients");
    cJSON* array = cJSON_AddArrayToObject(output, "ingredients");
    if (!cJSON_IsArray(ingredients)) {
        return;
    }

    const int count = cJSON_GetArraySize(ingredients);
    for (int i = 0; i < count; ++i) {
        cJSON* ingredient = cJSON_GetArrayItem(ingredients, i);
        cJSON* item = cJSON_CreateObject();
        AddString(item, "name", GetString(ingredient, "name"));
        AddNumber(item, "target_grams", GetNumber(ingredient, "target_grams"));
        AddNumber(item, "tolerance_grams", GetNumber(ingredient, "tolerance_grams"));
        cJSON_AddItemToArray(array, item);
    }
}

std::string AsciiLower(std::string value) {
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return value;
}

void ReplaceAll(std::string& text, const std::string& from, const std::string& to) {
    if (from.empty()) {
        return;
    }
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::string TrimQueryNoise(std::string text) {
    static const std::vector<std::string> kNoise = {
        " ", "\t", "\n", "?", "？", "!", "！", "。", "，", ",", "、", ".", "：", ":",
        "的", "了", "吗", "呢", "吧", "啊", "呀",
    };
    bool changed = true;
    while (changed && !text.empty()) {
        changed = false;
        for (const auto& noise : kNoise) {
            if (!noise.empty() && text.compare(0, noise.size(), noise) == 0) {
                text.erase(0, noise.size());
                changed = true;
                break;
            }
        }
    }
    changed = true;
    while (changed && !text.empty()) {
        changed = false;
        for (const auto& noise : kNoise) {
            if (!noise.empty() && text.size() >= noise.size() &&
                text.compare(text.size() - noise.size(), noise.size(), noise) == 0) {
                text.erase(text.size() - noise.size());
                changed = true;
                break;
            }
        }
    }
    return text;
}

std::string NormalizeSearchQuery(const std::string& raw_query) {
    static const std::vector<std::string> kFillers = {
        "用兔宝厨房", "在兔宝厨房", "兔宝厨房", "兔宝", "麻烦你", "请帮我", "帮我",
        "我想知道", "我想问一下", "我想问", "我想吃", "我想做", "我想要", "我想", "我要",
        "能不能", "可以吗", "介绍一下", "推荐一下", "查一下", "查询一下", "查找一下",
        "搜索一下", "搜一下", "查一查", "看一看", "看看", "怎么做", "如何做", "怎么制作",
        "如何制作", "制作方法", "的做法", "做法", "都有什么菜", "有哪些菜", "有什么菜",
        "都有啥菜", "有啥菜", "有些什么菜", "都有什么", "有哪些", "有什么", "有些什么",
        "都有啥", "有啥", "你们", "你家", "里面", "全部", "所有", "相关的", "相关", "关于",
        "一下", "菜谱", "食谱",
    };

    std::string query = raw_query;
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& filler : kFillers) {
            ReplaceAll(query, filler, "");
        }
        query = TrimQueryNoise(query);
    }
    return query;
}

bool ContainsText(const std::string& haystack, const std::string& needle) {
    return !needle.empty() && AsciiLower(haystack).find(AsciiLower(needle)) != std::string::npos;
}

bool IsUsefulMatchTerm(const std::string& term) {
    // 至少两个汉字，或三个 ASCII 字符，避免用“菜”“盐”等单字泛化匹配。
    return term.size() >= 6 || (term.size() >= 3 && term.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ") == std::string::npos);
}

bool MatchesSpokenQuery(cJSON* recipe, const std::string& raw_query,
                        const std::string& normalized_query) {
    const std::string name = GetString(recipe, "name");
    if (ContainsText(raw_query, name) || ContainsText(normalized_query, name) ||
        ContainsText(name, normalized_query)) {
        return true;
    }

    std::string tags = GetString(recipe, "tags");
    ReplaceAll(tags, "，", ",");
    ReplaceAll(tags, "、", ",");
    size_t start = 0;
    while (start <= tags.size()) {
        const size_t end = tags.find(',', start);
        const std::string tag = TrimQueryNoise(tags.substr(
            start, end == std::string::npos ? std::string::npos : end - start));
        if (IsUsefulMatchTerm(tag) &&
            (ContainsText(raw_query, tag) || ContainsText(normalized_query, tag))) {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }

    const std::string category = GetString(recipe, "category_name");
    return IsUsefulMatchTerm(category) && ContainsText(raw_query, category);
}

cJSON* SearchRecipes(const PropertyList& properties) {
    const std::string raw_query = properties["query"].value<std::string>();
    if (raw_query.size() > 192) {
        return ErrorResult("搜索内容过长，请只说菜名、食材或关键词。");
    }
    const std::string query = NormalizeSearchQuery(raw_query);
    ESP_LOGI(TAG, "Search query raw='%s' normalized='%s'", raw_query.c_str(), query.c_str());

    ApiResponse response = GetJson(query.empty() ? "/api/recipes" : "/api/recipes?q=" + UrlEncode(query));
    if (!response.error.empty()) {
        return ErrorResult(response.error);
    }
    JsonPtr root(response.json, DeleteJson);
    if (!cJSON_IsArray(root.get())) {
        return ErrorResult("兔宝返回的菜谱列表格式不正确。");
    }

    cJSON* display_list = root.get();
    JsonPtr matched(nullptr, DeleteJson);
    bool used_spoken_fallback = false;
    if (cJSON_GetArraySize(root.get()) == 0 && !query.empty() && raw_query != query) {
        ApiResponse all_response = GetJson("/api/recipes");
        if (all_response.error.empty()) {
            JsonPtr all(all_response.json, DeleteJson);
            if (cJSON_IsArray(all.get())) {
                matched.reset(cJSON_CreateArray());
                const int count = cJSON_GetArraySize(all.get());
                for (int i = 0; i < count; ++i) {
                    cJSON* recipe = cJSON_GetArrayItem(all.get(), i);
                    if (MatchesSpokenQuery(recipe, raw_query, query)) {
                        cJSON_AddItemToArray(matched.get(), cJSON_Duplicate(recipe, 1));
                    }
                }
                if (cJSON_GetArraySize(matched.get()) > 0) {
                    display_list = matched.get();
                    used_spoken_fallback = true;
                }
            }
        }
    }

    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddString(result, "query", query);
    cJSON* recipes = cJSON_AddArrayToObject(result, "recipes");
    const int total = cJSON_GetArraySize(display_list);
    const int limit = std::min(total, 5);

    for (int i = 0; i < limit; ++i) {
        cJSON* source = cJSON_GetArrayItem(display_list, i);
        cJSON* recipe = cJSON_CreateObject();
        AddNumber(recipe, "id", GetNumber(source, "id"));
        AddString(recipe, "name", GetString(source, "name"));
        AddString(recipe, "description", GetString(source, "description"));
        AddNumber(recipe, "step_count", GetNumber(source, "step_count"));
        AddNumber(recipe, "total_seconds", GetNumber(source, "total_seconds"));
        cJSON_AddItemToArray(recipes, recipe);
    }

    AddNumber(result, "count", limit);
    AddNumber(result, "total_found", total);
    if (used_spoken_fallback) {
        AddString(result, "match_mode", "spoken_phrase");
    }
    if (limit == 0) {
        AddString(result, "message", "兔宝中没有找到相关菜谱，可以换一个菜名、食材或关键词，或先浏览全部菜谱。");
    } else if (query.empty()) {
        AddString(result, "message", "这是兔宝全部菜谱中的前5道，共找到" + std::to_string(total) +
            "道。不要一次念完全部菜名，可简要报出几道并询问用户想吃什么，或按面包、蛋糕、饼干等类别继续搜索。");
    } else if (total > 1) {
        AddString(result, "message", "找到多个候选。用户没有明确选择时，先播报候选菜名，不要猜测 recipe_id。");
    }
    return result;
}

cJSON* GetRecipe(const PropertyList& properties) {
    const int recipe_id = properties["recipe_id"].value<int>();
    ApiResponse response = GetJson("/api/recipes/" + std::to_string(recipe_id));
    if (!response.error.empty()) {
        return ErrorResult(response.error);
    }
    JsonPtr root(response.json, DeleteJson);
    if (!cJSON_IsObject(root.get())) {
        return ErrorResult("兔宝返回的菜谱格式不正确。");
    }

    cJSON* source_steps = cJSON_GetObjectItemCaseSensitive(root.get(), "steps");
    if (!cJSON_IsArray(source_steps)) {
        return ErrorResult("菜谱缺少步骤数据。");
    }

    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddNumber(result, "recipe_id", recipe_id);
    AddString(result, "name", GetString(root.get(), "name"));
    AddString(result, "description", GetString(root.get(), "description"));

    cJSON* steps = cJSON_AddArrayToObject(result, "steps");
    const int total = cJSON_GetArraySize(source_steps);
    const int limit = std::min(total, 40);
    for (int i = 0; i < limit; ++i) {
        cJSON* source = cJSON_GetArrayItem(source_steps, i);
        cJSON* step = cJSON_CreateObject();
        AddNumber(step, "step_number", i + 1);
        AddString(step, "name", GetString(source, "name"));
        AddString(step, "kind", GetString(source, "kind"));
        AddNumber(step, "duration_seconds", GetNumber(source, "duration_seconds"));
        AddIngredients(source, step);
        cJSON_AddItemToArray(steps, step);
    }
    AddNumber(result, "step_count", total);
    AddString(result, "usage", "这是菜谱总览。逐步口头指导时应调用 get_recipe_step，每次只讲解一步，不要一次念完全部步骤。");
    return result;
}

cJSON* GetRecipeStep(const PropertyList& properties) {
    const int recipe_id = properties["recipe_id"].value<int>();
    const int step_number = properties["step_number"].value<int>();
    ApiResponse response = GetJson("/api/recipes/" + std::to_string(recipe_id));
    if (!response.error.empty()) {
        return ErrorResult(response.error);
    }
    JsonPtr root(response.json, DeleteJson);
    cJSON* steps = cJSON_GetObjectItemCaseSensitive(root.get(), "steps");
    if (!cJSON_IsArray(steps)) {
        return ErrorResult("菜谱缺少步骤数据。");
    }

    const int total = cJSON_GetArraySize(steps);
    if (step_number > total) {
        return ErrorResult("步骤编号超出范围，这份菜谱共有 " + std::to_string(total) + " 步。");
    }

    cJSON* source = cJSON_GetArrayItem(steps, step_number - 1);
    const std::string voice_text = GetString(source, "voice_text");
    std::string instruction = voice_text;
    if (instruction.empty()) {
        instruction = GetString(source, "name");
    }

    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddNumber(result, "recipe_id", recipe_id);
    AddString(result, "recipe_name", GetString(root.get(), "name"));
    AddNumber(result, "step_number", step_number);
    AddNumber(result, "total_steps", total);
    AddString(result, "name", GetString(source, "name"));
    AddString(result, "kind", GetString(source, "kind"));
    AddString(result, "instruction", instruction);
    AddNumber(result, "duration_seconds", GetNumber(source, "duration_seconds"));
    AddIngredients(source, result);
    cJSON_AddBoolToObject(result, "is_last", step_number == total);

    if (GetString(source, "kind") == "weigh") {
        AddString(result, "reminder", "这是称重步骤，应逐项说明原料和目标克数，并提醒以兔宝称重确认为准，不能虚构已经完成。");
    } else if (GetString(source, "kind") == "timer") {
        AddString(result, "reminder", "这是计时步骤，应说明需要计时；不要虚构计时已经结束。");
    }
    return result;
}

}  // namespace

void InitializeHongpeiTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.hongpei.search_recipes",
        "搜索兔宝家庭美食中已收录的菜谱。用户说出菜名、食材或关键词时，提取核心搜索词填入query，不要把“帮我查一下”“用兔宝厨房”等指令原文填入。用户询问全部菜谱、有什么菜时，query留空或省略。普通美食闲聊不要强行调用。返回最多5个候选及其真实recipe_id。用户未明确选择哪一道菜时，先播报候选并询问，不要猜测ID。",
        PropertyList({
            Property("query", kPropertyTypeString, std::string("")),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            return SearchRecipes(properties);
        });

    mcp.AddTool(
        "self.hongpei.get_recipe",
        "根据recipe_id获取兔宝菜谱总览，包括步骤名称、类型、预计时间和称重原料。recipe_id必须来自search_recipes结果或用户明确指定，不能编造。需要逐步指导时，随后调用get_recipe_step，每次只向用户讲解当前一步，不要一次念完整个菜谱。",
        PropertyList({
            Property("recipe_id", kPropertyTypeInteger, 1, 100000),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            return GetRecipe(properties);
        });

    mcp.AddTool(
        "self.hongpei.get_recipe_step",
        "获取兔宝菜谱的指定一步及该步原料克数，step_number从1开始。用于用户询问第一步、下一步、当前怎么做、这一步放多少克原料。若不知道步骤编号，先调用get_recipe查看总览。只讲解返回的这一步，不自行修改配方或省略称重、计时要求；这是只读查询，不代表步骤已经开始或完成。",
        PropertyList({
            Property("recipe_id", kPropertyTypeInteger, 1, 100000),
            Property("step_number", kPropertyTypeInteger, 1, 100),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            return GetRecipeStep(properties);
        });

    ESP_LOGI(TAG, "Read-only Hongpei recipe tools registered");
}
