#include <cstring>
#include <json-c/json.h>
#include "json_object_ref.h"
#include "sfo.h"

static constexpr uint32_t SFO_MAGIC = 0x46535000;

namespace SFO {
    const char* GetString(const char* buffer, size_t size, const char *name)
    {
        if (buffer == nullptr || name == nullptr || size < sizeof(SfoHeader))
            return nullptr;

        const SfoHeader* header = reinterpret_cast<const SfoHeader*>(buffer);
        const SfoEntry* entries =
                reinterpret_cast<const SfoEntry*>(buffer + sizeof(SfoHeader));

        if (header->magic != SFO_MAGIC)
            return nullptr;

        if (header->count > (size - sizeof(SfoHeader)) / sizeof(SfoEntry))
            return nullptr;

        if (header->keyofs > size || header->valofs > size)
            return nullptr;

        for (uint32_t i = 0; i < header->count; i++) {
            if (entries[i].nameofs >= size - header->keyofs)
                continue;

            size_t key_offset = static_cast<size_t>(header->keyofs) + entries[i].nameofs;
            const char* key = buffer + key_offset;
            if (memchr(key, '\0', size - key_offset) == nullptr)
                continue;

            if (strcmp(key, name) == 0)
            {
                if (entries[i].dataofs >= size - header->valofs)
                    return nullptr;

                size_t val_offset = static_cast<size_t>(header->valofs) + entries[i].dataofs;
                const char* value = buffer + val_offset;
                if (memchr(value, '\0', size - val_offset) == nullptr)
                    return nullptr;

                return value;
            }
        }
        
        return nullptr;
    }

    std::map<std::string, std::string> GetParams(const char* buffer, size_t size)
    {
        std::map<std::string, std::string> out;

        if (buffer == nullptr || size < sizeof(SfoHeader))
            return out;

        const SfoHeader* header = reinterpret_cast<const SfoHeader*>(buffer);
        const SfoEntry* entries =
                reinterpret_cast<const SfoEntry*>(buffer + sizeof(SfoHeader));

        if (header->magic != SFO_MAGIC)
            return out;

        if (header->count > (size - sizeof(SfoHeader)) / sizeof(SfoEntry))
            return out;

        if (header->keyofs > size || header->valofs > size)
            return out;

        for (uint32_t i = 0; i < header->count; i++) {
            if (entries[i].nameofs >= size - header->keyofs)
                continue;

            size_t key_offset = static_cast<size_t>(header->keyofs) + entries[i].nameofs;
            const char* key = buffer + key_offset;
            if (memchr(key, '\0', size - key_offset) == nullptr)
                continue;

            if (entries[i].dataofs >= size - header->valofs)
                continue;

            size_t val_offset = static_cast<size_t>(header->valofs) + entries[i].dataofs;
            if (entries[i].type == 2)
            {
                const char* value = buffer + val_offset;
                if (memchr(value, '\0', size - val_offset) == nullptr)
                    continue;
                out.insert(std::make_pair(key, value));
            }
            else
            {
                if (size - val_offset < sizeof(uint32_t))
                    continue;
                uint32_t value = 0;
                memcpy(&value, buffer + val_offset, sizeof(value));
                out.insert(std::make_pair(key, std::to_string(value)));
            }
        }

        return out;
    }

    std::map<std::string, std::string> GetParamsFromParamJson(const char* buffer, size_t size)
    {
        std::map<std::string, std::string> out;
        const char* value;

        json_object *parent_obj = json_tokener_parse(buffer);
        JsonObjectRef parent_obj_ref(parent_obj);
        
        value = json_object_get_string(json_object_object_get(parent_obj, "contentId"));
        if (value != nullptr)
            out.insert(std::make_pair("contentId", value));

        value = json_object_get_string(json_object_object_get(parent_obj, "contentVersion"));
        if (value != nullptr)
            out.insert(std::make_pair("contentVersion", value));

        value = json_object_get_string(json_object_object_get(parent_obj, "requiredSystemSoftwareVersion"));
        if (value != nullptr)
            out.insert(std::make_pair("requiredSystemSoftwareVersion", value));

        json_object *localizedParameters = json_object_object_get(parent_obj, "localizedParameters");
        if (localizedParameters != nullptr)
        {
            const char* defaultLanguage = json_object_get_string(json_object_object_get(localizedParameters, "defaultLanguage"));

            if (defaultLanguage != nullptr)
            {
                json_object *lang_region = json_object_object_get(localizedParameters, defaultLanguage);
                if (lang_region != nullptr)
                {
                    const char* titleName = json_object_get_string(json_object_object_get(lang_region, "titleName"));
                    if (titleName != nullptr)
                        out.insert(std::make_pair("titleName", titleName));
                }
            }
        }

        value = json_object_get_string(json_object_object_get(parent_obj, "sdkVersion"));
        if (value != nullptr)
            out.insert(std::make_pair("sdkVersion", value));

        value = json_object_get_string(json_object_object_get(parent_obj, "titleId"));
        if (value != nullptr)
            out.insert(std::make_pair("titleId", value));

        return out;
    }
}