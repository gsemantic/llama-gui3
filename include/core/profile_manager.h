#pragma once

#include <string>
#include <vector>
#include <functional>

namespace llama_gui {
namespace core {

class Settings;

/**
 * @class ProfileManager
 * @brief Единый менеджер профилей настроек
 *
 * Заменяет дублирующийся код из Settings, ConfigManager и ProfileAdapter.
 * Все операции CRUD с профилями проходят через этот класс.
 *
 * Поток данных:
 *   ProfileManager::loadProfile(name)
 *     → читает profiles/<name>.json
 *     → нормализует JSON (resolveDuplicates)
 *     → вызывает Settings::deserialize_from_json()
 *     → обновляет current_profile_name_
 *
 *   ProfileManager::saveProfile(name)
 *     → вызывает Settings::serialize_to_json()
 *     → пишет в profiles/<name>.json
 */
class ProfileManager {
public:
    ProfileManager();
    ~ProfileManager();

    ProfileManager(const ProfileManager&) = delete;
    ProfileManager& operator=(const ProfileManager&) = delete;

    // =========================================================================
    // Инициализация
    // =========================================================================

    void bindSettings(Settings* settings);
    void setProfilesDirectory(const std::string& path);
    std::string getProfilesDirectory() const;

    // =========================================================================
    // CRUD операции
    // =========================================================================

    std::vector<std::string> listProfiles() const;
    bool loadProfile(const std::string& profile_name);
    bool saveProfile(const std::string& profile_name = "");
    bool deleteProfile(const std::string& profile_name);
    bool renameProfile(const std::string& old_name, const std::string& new_name);
    bool loadLastProfile();

    // =========================================================================
    // Текущий профиль
    // =========================================================================

    std::string getCurrentProfileName() const;
    void setCurrentProfileName(const std::string& name);

    // =========================================================================
    // Синхронизация
    // =========================================================================

    bool synchronizeAtStartup();

    // =========================================================================
    // Нормализация JSON (Phase 2)
    // =========================================================================

    static std::string resolveDuplicates(const std::string& json_str);

private:
    Settings* settings_ = nullptr;
    std::string profiles_directory_ = "profiles";
    std::string current_profile_name_;

    std::string getProfilePath(const std::string& profile_name) const;
};

} // namespace core
} // namespace llama_gui
