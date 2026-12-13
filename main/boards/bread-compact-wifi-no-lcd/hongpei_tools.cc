#include "hongpei_tools.h"

#include "board.h"
#include "config.h"
#include "mcp_server.h"

#include <cJSON.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr const char* TAG = "HongpeiTools";
constexpr size_t kMaxResponseBytes = 48 * 1024;

struct ApiResponse {
    cJSON* json = nullptr;
    std::string error;
    std::string detail;
    int status = 0;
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

void AddOptionalNumber(cJSON* object, const char* key, cJSON* source, const char* source_key) {
    cJSON* value = cJSON_GetObjectItemCaseSensitive(source, source_key);
    if (cJSON_IsNumber(value)) {
        AddNumber(object, key, value->valuedouble);
    } else {
        cJSON_AddNullToObject(object, key);
    }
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

ApiResponse RequestJson(const std::string& method, const std::string& path,
                        const std::string& request_body = "", int timeout_ms = 3500,
                        const char* base = HONGPEI_BASE_URL,
                        const char* service_name = "兔宝厨房") {
    std::string base_url = base;
    const std::string service = service_name;
    while (!base_url.empty() && base_url.back() == '/') {
        base_url.pop_back();
    }

    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    http->SetTimeout(timeout_ms);
    const std::string url = base_url + path;
    ESP_LOGI(TAG, "%s %s", method.c_str(), path.c_str());
    if (!request_body.empty()) {
        http->SetHeader("Content-Type", "application/json");
        http->SetContent(std::string(request_body));
    }

    if (!http->Open(method, url)) {
        ESP_LOGW(TAG, "Connection failed: %s, error=0x%x", path.c_str(), http->GetLastError());
        return {nullptr, "无法连接" + service + "，请确认设备已开机且与小智在同一网络。", "", 0};
    }

    const int status = http->GetStatusCode();
    const size_t body_length = http->GetBodyLength();
    if (body_length != 0 && body_length != static_cast<size_t>(-1) &&
        body_length > kMaxResponseBytes) {
        http->Close();
        ESP_LOGW(TAG, "Response too large: %u bytes", static_cast<unsigned>(body_length));
        return {nullptr, service + "返回的数据过大，已停止读取。", "", status};
    }

    std::string body = http->ReadAll();
    http->Close();
    if (body.size() > kMaxResponseBytes) {
        ESP_LOGW(TAG, "Response exceeded limit: %u bytes", static_cast<unsigned>(body.size()));
        return {nullptr, service + "返回的数据过大，已停止读取。", "", status};
    }

    cJSON* json = nullptr;
    if (!body.empty()) {
        json = cJSON_ParseWithLength(body.c_str(), body.size());
        if (json == nullptr) {
            ESP_LOGW(TAG, "Invalid JSON for %s, body=%u bytes", path.c_str(),
                     static_cast<unsigned>(body.size()));
            if (status >= 200 && status < 300) {
                return {nullptr, service + "返回的数据无法解析。", "", status};
            }
        }
    }

    if (status < 200 || status >= 300) {
        std::string detail = GetString(json, "detail");
        DeleteJson(json);
        if (detail.empty()) {
            if (status == 404) {
                detail = "没有找到对应的" + service + "数据或接口。";
            } else if (status == 409) {
                detail = "当前状态不能执行这个操作。";
            } else {
                detail = service + "暂时不可用（HTTP " + std::to_string(status) + "）。";
            }
        }
        ESP_LOGW(TAG, "HTTP %d for %s: %s", status, path.c_str(), detail.c_str());
        return {nullptr, detail, detail, status};
    }
    if (json == nullptr) {
        return {nullptr, service + "没有返回有效数据。", "", status};
    }
    return {json, "", "", status};
}

ApiResponse GetJson(const std::string& path) {
    return RequestJson("GET", path);
}

ApiResponse PostJson(const std::string& path, const std::string& body, int timeout_ms = 10000) {
    return RequestJson("POST", path, body, timeout_ms);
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

cJSON* SearchRecipes(const std::string& raw_query) {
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

cJSON* GetRecipe(int recipe_id) {
    if (recipe_id <= 0) {
        return ErrorResult("请先提供来自搜索结果的真实recipe_id。");
    }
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
    AddString(result, "usage", "逐步指导用recipe_step，每次只讲一步。");
    return result;
}

cJSON* GetRecipeStep(int recipe_id, int step_number) {
    if (recipe_id <= 0 || step_number <= 0) {
        return ErrorResult("请提供真实recipe_id和从1开始的step_number。");
    }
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

void AddRunIngredients(cJSON* step, cJSON* output) {
    cJSON* ingredients = cJSON_GetObjectItemCaseSensitive(step, "ingredients");
    cJSON* array = cJSON_AddArrayToObject(output, "ingredients");
    if (!cJSON_IsArray(ingredients)) {
        return;
    }
    const int count = std::min(cJSON_GetArraySize(ingredients), 20);
    for (int i = 0; i < count; ++i) {
        cJSON* source = cJSON_GetArrayItem(ingredients, i);
        cJSON* item = cJSON_CreateObject();
        AddNumber(item, "id", GetNumber(source, "id"));
        AddString(item, "name", GetString(source, "name"));
        AddNumber(item, "target_grams", GetNumber(source, "target_grams"));
        AddNumber(item, "tolerance_grams", GetNumber(source, "tolerance_grams"));
        AddOptionalNumber(item, "actual_grams", source, "actual_grams");
        AddString(item, "status", GetString(source, "status"));
        AddString(item, "verdict", GetString(source, "verdict"));
        cJSON_AddItemToArray(array, item);
    }
}

void AddStepSummary(cJSON* step, cJSON* output) {
    if (!cJSON_IsObject(step)) {
        return;
    }
    AddNumber(output, "step_id", GetNumber(step, "id"));
    AddNumber(output, "step_number", GetNumber(step, "sort") + 1);
    AddString(output, "name", GetString(step, "name"));
    AddString(output, "kind", GetString(step, "kind"));
    AddString(output, "status", GetString(step, "status"));
    AddString(output, "instruction", GetString(step, "voice_text"));
    AddNumber(output, "duration_seconds", GetNumber(step, "duration_seconds"));
    AddNumber(output, "remaining_seconds", GetNumber(step, "remaining_seconds"));
    cJSON_AddBoolToObject(output, "paused", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(step, "paused")));
    AddRunIngredients(step, output);
}

void AddRunState(cJSON* state, cJSON* result) {
    cJSON* run = cJSON_GetObjectItemCaseSensitive(state, "run");
    if (!cJSON_IsObject(run)) {
        return;
    }
    AddNumber(result, "run_id", GetNumber(run, "id"));
    AddNumber(result, "recipe_id", GetNumber(run, "recipe_id"));
    AddString(result, "recipe_name", GetString(run, "recipe_name"));
    AddString(result, "run_status", GetString(run, "status"));
    AddNumber(result, "scale_device_id", GetNumber(run, "device_id"));
    cJSON_AddBoolToObject(result, "scale_online", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(run, "device_online")));

    cJSON* current = cJSON_GetObjectItemCaseSensitive(state, "current_step");
    if (cJSON_IsObject(current)) {
        cJSON* step = cJSON_AddObjectToObject(result, "current_step");
        AddStepSummary(current, step);
    }

    cJSON* alarms = cJSON_GetObjectItemCaseSensitive(state, "alarms");
    cJSON* alarm_array = cJSON_AddArrayToObject(result, "alarms");
    if (cJSON_IsArray(alarms)) {
        const int count = std::min(cJSON_GetArraySize(alarms), 5);
        for (int i = 0; i < count; ++i) {
            cJSON* source = cJSON_GetArrayItem(alarms, i);
            cJSON* alarm = cJSON_CreateObject();
            AddNumber(alarm, "id", GetNumber(source, "id"));
            AddString(alarm, "kind", GetString(source, "kind"));
            AddString(alarm, "message", GetString(source, "message"));
            cJSON_AddItemToArray(alarm_array, alarm);
        }
    }
    AddString(result, "usage", "remaining_seconds为剩余秒数；ingredients中done才是已确认；有alarms优先提醒。");
}

cJSON* RunStateResult(const std::string& action, cJSON* state) {
    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddString(result, "action", action);
    AddRunState(state, result);
    return result;
}

bool LoadRun(int requested_run_id, JsonPtr& state, std::string& error) {
    int run_id = requested_run_id;
    if (run_id == 0) {
        ApiResponse list_response = GetJson("/api/runs?status=running&limit=2");
        if (!list_response.error.empty()) {
            error = list_response.error;
            return false;
        }
        JsonPtr list(list_response.json, DeleteJson);
        if (!cJSON_IsArray(list.get())) {
            error = "兔宝返回的进行中制作列表格式不正确。";
            return false;
        }
        const int count = cJSON_GetArraySize(list.get());
        if (count == 0) {
            error = "现在没有正在进行的制作。可以先搜索菜谱，用户明确开始后再调用start_run。";
            return false;
        }
        if (count > 1) {
            std::string ids;
            for (int i = 0; i < count; ++i) {
                if (!ids.empty()) {
                    ids += "、";
                }
                ids += std::to_string(static_cast<int>(GetNumber(cJSON_GetArrayItem(list.get(), i), "id")));
            }
            error = "有多个正在进行的制作（ID：" + ids + "），请在run_id中明确指定要操作哪一个。";
            return false;
        }
        run_id = static_cast<int>(GetNumber(cJSON_GetArrayItem(list.get(), 0), "id"));
    }

    ApiResponse run_response = GetJson("/api/runs/" + std::to_string(run_id));
    if (!run_response.error.empty()) {
        error = run_response.error;
        return false;
    }
    if (!cJSON_IsObject(run_response.json)) {
        DeleteJson(run_response.json);
        error = "兔宝返回的制作状态格式不正确。";
        return false;
    }
    state.reset(run_response.json);
    return true;
}

cJSON* GetScaleStatus() {
    ApiResponse response = GetJson("/api/device/" + std::to_string(HONGPEI_SCALE_DEVICE_ID) + "/state");
    if (!response.error.empty()) {
        return ErrorResult(response.error);
    }
    JsonPtr state(response.json, DeleteJson);
    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddNumber(result, "scale_device_id", GetNumber(state.get(), "device_id"));
    AddString(result, "scale_name", GetString(state.get(), "name"));
    const bool online = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(state.get(), "online"));
    cJSON_AddBoolToObject(result, "online", online);

    const double now = GetNumber(state.get(), "server_now");
    const double sample_at = GetNumber(state.get(), "last_sample_at");
    const double seen_at = GetNumber(state.get(), "last_seen_at");
    const double sample_age = sample_at > 0 ? std::max(0.0, now - sample_at) : -1;
    const double seen_age = seen_at > 0 ? std::max(0.0, now - seen_at) : -1;
    cJSON_AddBoolToObject(result, "weight_fresh",
        online && sample_age >= 0 && sample_age <= 5);
    if (online) {
        AddNumber(result, "weight_grams", GetNumber(state.get(), "last_grams"));
    }
    if (sample_age >= 0) {
        AddNumber(result, "weight_age_seconds", sample_age);
    }
    if (seen_age >= 0) {
        AddNumber(result, "last_seen_age_seconds", seen_age);
    }

    cJSON* session = cJSON_GetObjectItemCaseSensitive(state.get(), "session");
    if (cJSON_IsObject(session)) {
        cJSON* item = cJSON_AddObjectToObject(result, "active_weigh_session");
        AddNumber(item, "session_id", GetNumber(session, "id"));
        AddString(item, "kind", GetString(session, "kind"));
        AddNumber(item, "run_id", GetNumber(session, "run_id"));
        AddNumber(item, "target_grams", GetNumber(session, "target_grams"));
        AddNumber(item, "tolerance_grams", GetNumber(session, "tolerance_grams"));
        AddString(item, "status", GetString(session, "status"));
        AddOptionalNumber(item, "reached_grams", session, "reached_grams");
        AddOptionalNumber(item, "final_grams", session, "final_grams");
        AddNumber(item, "within_count", GetNumber(session, "within_count"));
    }

    if (!online) {
        AddString(result, "warning", "秤离线，不能报告当前重量或承诺命令已送达。");
    } else if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(result, "weight_fresh"))) {
        AddString(result, "warning", "重量数据超过5秒未更新。");
    }
    return result;
}

cJSON* KitchenCommand(const std::string& action, int recipe_id, int run_id) {
    if (action == "start_run") {
        if (recipe_id <= 0) {
            return ErrorResult("开始制作必须提供来自搜索结果的真实recipe_id。");
        }
        ApiResponse active_response = GetJson("/api/runs?status=running&limit=2");
        if (!active_response.error.empty()) {
            return ErrorResult(active_response.error);
        }
        JsonPtr active_list(active_response.json, DeleteJson);
        if (cJSON_GetArraySize(active_list.get()) > 0) {
            return ErrorResult("已经有进行中的制作，不能重复开始。先查询当前步骤；如需放弃原制作，请在兔宝网页明确操作。");
        }
        const std::string body = "{\"recipe_id\":" + std::to_string(recipe_id) +
            ",\"device_id\":" + std::to_string(HONGPEI_SCALE_DEVICE_ID) +
            ",\"mode\":\"guide\"}";
        ApiResponse response = PostJson("/api/runs", body);
        if (!response.error.empty()) {
            return ErrorResult(response.error);
        }
        JsonPtr state(response.json, DeleteJson);
        return RunStateResult(action, state.get());
    }

    if (action == "tare") {
        ApiResponse response = PostJson(
            "/api/devices/" + std::to_string(HONGPEI_SCALE_DEVICE_ID) + "/tare", "{}", 8000);
        if (!response.error.empty()) {
            return ErrorResult(response.error);
        }
        JsonPtr result_json(response.json, DeleteJson);
        cJSON* result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        AddString(result, "action", action);
        AddString(result, "status", "queued");
        AddString(result, "message", "归零命令已进入兔宝队列，不代表秤已经完成归零。稍后读取实时重量确认。");
        return result;
    }

    if (action != "current_step" && action != "next_step" &&
        action != "timer_status" && action != "pause_timer" && action != "resume_timer") {
        return ErrorResult("不支持的厨房动作：" + action +
            "。可用：start_run、current_step、next_step、timer_status、pause_timer、resume_timer、tare。");
    }

    std::string error;
    JsonPtr state(nullptr, DeleteJson);
    if (!LoadRun(run_id, state, error)) {
        return ErrorResult(error);
    }
    cJSON* current = cJSON_GetObjectItemCaseSensitive(state.get(), "current_step");
    if (!cJSON_IsObject(current)) {
        cJSON* result = ErrorResult("当前没有进行中的步骤；请查看run_status，制作可能已经结束。");
        AddRunState(state.get(), result);
        return result;
    }
    const int step_id = static_cast<int>(GetNumber(current, "id"));
    const std::string kind = GetString(current, "kind");

    if (action == "timer_status" || action == "pause_timer" || action == "resume_timer") {
        if (kind != "timer") {
            return ErrorResult("当前步骤不是计时器，不能查询或暂停菜谱计时。");
        }
        if (action == "pause_timer" && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(current, "paused"))) {
            return ErrorResult("这个计时器已经暂停，不要重复暂停。");
        }
        if (action == "resume_timer" && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(current, "paused"))) {
            return ErrorResult("这个计时器正在运行，不需要继续。");
        }
    }

    if (action == "next_step") {
        if (kind == "weigh") {
            return ErrorResult("这是称重步骤，必须由兔宝和厨房秤完成当前原料确认，不能用语音“下一步”跳过。");
        }
        if (kind == "timer") {
            return ErrorResult("计时步骤不能用“下一步”跳过。计时结束后兔宝会自动推进；也可以在网页上明确选择跳过。");
        }
        ApiResponse response = PostJson(
            "/api/runs/" + std::to_string(static_cast<int>(GetNumber(cJSON_GetObjectItemCaseSensitive(state.get(), "run"), "id"))) +
            "/steps/" + std::to_string(step_id) + "/complete", "{}");
        if (!response.error.empty()) {
            return ErrorResult(response.error);
        }
        JsonPtr new_state(response.json, DeleteJson);
        return RunStateResult(action, new_state.get());
    }

    if (action == "pause_timer" || action == "resume_timer") {
        const int active_run_id = static_cast<int>(GetNumber(cJSON_GetObjectItemCaseSensitive(state.get(), "run"), "id"));
        const std::string path = "/api/runs/" + std::to_string(active_run_id) + "/steps/" +
            std::to_string(step_id) + (action == "pause_timer" ? "/pause" : "/resume");
        ApiResponse response = PostJson(path, "{}");
        if (!response.error.empty()) {
            return ErrorResult(response.error);
        }
        JsonPtr new_state(response.json, DeleteJson);
        return RunStateResult(action, new_state.get());
    }

    cJSON* result = RunStateResult(action, state.get());
    if (action == "timer_status") {
        AddNumber(result, "remaining_seconds", GetNumber(current, "remaining_seconds"));
        cJSON_AddBoolToObject(result, "paused", cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(current, "paused")));
    }
    return result;
}

cJSON* StartQuickWeigh(int target, int tolerance) {
    if (target <= 0 || target > 100000 || tolerance < 0 || tolerance > 1000) {
        return ErrorResult("目标克数或允许误差超出范围。");
    }

    ApiResponse scale_response = GetJson(
        "/api/device/" + std::to_string(HONGPEI_SCALE_DEVICE_ID) + "/state");
    if (!scale_response.error.empty()) {
        return ErrorResult(scale_response.error);
    }
    JsonPtr scale(scale_response.json, DeleteJson);
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(scale.get(), "online"))) {
        return ErrorResult("厨房秤当前离线，无法开始目标称重。请先接通秤并确认在线。");
    }

    char request_id[48];
    std::snprintf(request_id, sizeof(request_id), "xz-%llx-%08lx",
                  static_cast<unsigned long long>(esp_timer_get_time()),
                  static_cast<unsigned long>(esp_random()));
    char body[256];
    std::snprintf(body, sizeof(body),
                  "{\"device_id\":%d,\"kind\":\"quick\",\"target_grams\":%d,"
                  "\"tolerance_grams\":%d,\"confirm_mode\":\"manual\",\"client_request_id\":\"%s\"}",
                  HONGPEI_SCALE_DEVICE_ID, target, tolerance, request_id);

    ApiResponse response = PostJson("/api/weigh/sessions", body);
    if (!response.error.empty()) {
        return ErrorResult(response.error);
    }
    JsonPtr root(response.json, DeleteJson);
    cJSON* session = cJSON_GetObjectItemCaseSensitive(root.get(), "session");
    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddString(result, "action", "start_quick_weigh");
    if (cJSON_IsObject(session)) {
        AddNumber(result, "session_id", GetNumber(session, "id"));
        AddString(result, "status", GetString(session, "status"));
    }
    AddNumber(result, "target_grams", target);
    AddNumber(result, "tolerance_grams", tolerance);
    AddString(result, "message",
        "目标称重已创建。请提示用户慢慢添加原料，随后调用get_scale_status读取实时重量；"
        "达到目标后仍需在厨房秤或兔宝网页确认，不能由语音自动确认。");
    return result;
}

cJSON* SetIndependentTimer(const std::string& action, int minutes) {
    if (action != "start" && action != "hold" && action != "resume" && action != "reset") {
        return ErrorResult("计时器动作只能是start、hold、resume或reset。");
    }
    if (minutes < 1 || minutes > 90) {
        return ErrorResult("独立计时只支持1到90分钟。");
    }

    ApiResponse scale_response = GetJson(
        "/api/device/" + std::to_string(HONGPEI_SCALE_DEVICE_ID) + "/state");
    if (!scale_response.error.empty()) {
        return ErrorResult(scale_response.error);
    }
    JsonPtr scale(scale_response.json, DeleteJson);
    if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(scale.get(), "online"))) {
        return ErrorResult("厨房秤当前离线，独立计时命令尚未送达。");
    }

    const std::string body = "{\"action\":\"" + action +
        "\",\"minutes\":" + std::to_string(minutes) + "}";
    ApiResponse response = PostJson(
        "/api/devices/" + std::to_string(HONGPEI_SCALE_DEVICE_ID) + "/timer", body);
    if (!response.error.empty()) {
        return ErrorResult(response.error);
    }
    JsonPtr root(response.json, DeleteJson);
    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddString(result, "action", action);
    AddNumber(result, "minutes", minutes);
    AddString(result, "status", "queued");
    AddString(result, "message",
        "独立计时命令已进入队列，等待厨房秤下一次心跳取走。"
        "兔宝没有回传这个独立计时器的剩余时间，因此不能回答还剩几秒，也不能声称计时已经结束。"
        "若需要可查询、可暂停并与菜谱步骤同步的倒计时，请使用当前制作中的timer_status/pause_timer/resume_timer。");
    return result;
}

cJSON* GetTemperature() {
    ApiResponse response = RequestJson("GET", "/api", "", 2500, CEWEN_BASE_URL, "测温网关");
    if (!response.error.empty()) {
        return ErrorResult(response.error);
    }
    JsonPtr state(response.json, DeleteJson);
    if (!cJSON_IsObject(state.get())) {
        return ErrorResult("测温网关返回的数据格式不正确。");
    }

    cJSON* result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    AddString(result, "device", "cewen");
    AddOptionalNumber(result, "outlet_c", state.get(), "temp");
    AddString(result, "outlet_source", GetString(state.get(), "source"));
    AddOptionalNumber(result, "outlet_max_c", state.get(), "max");
    AddOptionalNumber(result, "outlet_min_c", state.get(), "min");
    AddOptionalNumber(result, "indoor_c", state.get(), "env_t");
    AddOptionalNumber(result, "indoor_humidity_percent", state.get(), "env_h");
    AddOptionalNumber(result, "indoor_age_seconds", state.get(), "env_age_s");
    cJSON_AddBoolToObject(result, "gd32_online", GetNumber(state.get(), "gd") == 1);
    cJSON_AddBoolToObject(result, "wifi_connected", GetNumber(state.get(), "wifi") == 1);
    AddOptionalNumber(result, "wifi_rssi_dbm", state.get(), "rssi");
    AddOptionalNumber(result, "uptime_seconds", state.get(), "uptime_s");
    AddString(result, "gateway_version", GetString(state.get(), "version"));

    if (!cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(state.get(), "temp"))) {
        AddString(result, "outlet_warning", "出风口温度暂时无效，应明确说读不到，不要猜测。");
    }
    if (!cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(state.get(), "env_t"))) {
        AddString(result, "indoor_temperature_warning", "还没有读到有效的室内温度，不要猜测。");
    }
    if (!cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(state.get(), "env_h"))) {
        AddString(result, "indoor_humidity_warning", "室内湿度暂无30秒内的有效读数，不要播报旧湿度；这不影响报告最近一次室内温度。");
    }
    if (GetNumber(state.get(), "gd") != 1) {
        AddString(result, "gd32_warning", "GD32中控链路当前离线。");
    }
    AddString(result, "usage",
        "outlet_c是出风口温度；outlet_source=node表示无线节点，max6675表示网关热电偶兜底，none表示无效。"
        "indoor_c是最近一次有效室内温度，非null时直接按该值回答；超过30秒时可称为最近一次测到的温度，不要声称是刚刚实时测得，用户追问时效时依据indoor_age_seconds说明。"
        "indoor_humidity_percent只代表30秒内的有效湿度，为null时不要播报旧湿度。按用户问题选择对应数值，不要把出风口温度当成室内温度。");
    return result;
}

cJSON* DispatchKitchen(const PropertyList& properties) {
    const std::string action = properties["action"].value<std::string>();
    const std::string query = properties["query"].value<std::string>();
    const std::string option = properties["option"].value<std::string>();
    const int recipe_id = properties["recipe_id"].value<int>();
    const int step_number = properties["step_number"].value<int>();
    const int run_id = properties["run_id"].value<int>();
    const int value = properties["value"].value<int>();
    const int tolerance = properties["tolerance"].value<int>();

    if (action == "search" || action == "search_recipes") {
        return SearchRecipes(query);
    }
    if (action == "recipe" || action == "get_recipe") {
        return GetRecipe(recipe_id);
    }
    if (action == "recipe_step" || action == "get_recipe_step") {
        return GetRecipeStep(recipe_id, step_number);
    }
    if (action == "scale" || action == "get_scale_status") {
        return GetScaleStatus();
    }
    if (action == "temperature" || action == "cewen_status") {
        return GetTemperature();
    }
    if (action == "weigh" || action == "start_quick_weigh") {
        return StartQuickWeigh(value, tolerance);
    }
    if (action == "independent_timer") {
        return SetIndependentTimer(option, value);
    }
    if (action == "start_run" || action == "current_step" || action == "next_step" ||
        action == "timer_status" || action == "pause_timer" || action == "resume_timer" ||
        action == "tare") {
        return KitchenCommand(action, recipe_id, run_id);
    }
    return ErrorResult("未知action：" + action +
        "。可用search、recipe、recipe_step、scale、temperature、weigh、start_run、current_step、next_step、"
        "timer_status、pause_timer、resume_timer、tare、independent_timer。");
}

}  // namespace

void InitializeHongpeiTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.hongpei.kitchen",
        "兔宝厨房与cewen测温。仅在用户明确提到兔宝、菜谱、称重、厨房计时、出风口温度、室内温湿度或测温网关/GD32状态时调用，普通闲聊和天气问题不要调用。action：search（query搜菜名/食材，空query列全部）、recipe、recipe_step、scale（重量和秤状态）、temperature（出风口、室内温湿度、网关和GD32状态）、weigh（value目标克数）、start_run、current_step、next_step、timer_status、pause_timer、resume_timer、tare、independent_timer（option为start/hold/resume/reset，value为1到90分钟）。run_id仅在多个制作时指定。实时数据以返回为准；称重和计时不能跳过，queued仅表示已入队，独立计时不回传剩余时间。",
        PropertyList({
            Property("action", kPropertyTypeString),
            Property("query", kPropertyTypeString, std::string("")),
            Property("option", kPropertyTypeString, std::string("")),
            Property("recipe_id", kPropertyTypeInteger, 0, 0, 100000),
            Property("step_number", kPropertyTypeInteger, 0, 0, 100),
            Property("run_id", kPropertyTypeInteger, 0, 0, 100000),
            Property("value", kPropertyTypeInteger, 0, 0, 100000),
            Property("tolerance", kPropertyTypeInteger, 2, 0, 1000),
        }),
        [](const PropertyList& properties) -> ReturnValue {
            return DispatchKitchen(properties);
        });

    ESP_LOGI(TAG, "Hongpei kitchen tool registered");
}
