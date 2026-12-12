#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GManager.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/GameManager.hpp>
#include <Geode/modify/ChallengesPage.hpp>
#include <Geode/modify/RewardUnlockLayer.hpp>

using namespace geode::prelude;

#define STATIC_BOOL_SETTING(name, jsonName) \
    static bool s_##name = false; \
    $on_mod(DataLoaded) { \
        s_##name = Mod::get()->getSettingValue<bool>(#jsonName); \
        listenForSettingChanges<bool>(#jsonName, +[](bool value) { \
            s_##name = value; \
        }); \
    }

STATIC_BOOL_SETTING(saveLLM, save-llm);

void saveDictToFile(std::shared_ptr<DS_Dictionary> dict, std::string filename, geode::Function<void()> callback) {
    auto now = asp::Instant::now();

    async::spawn(arc::spawnBlocking<void>([dict, filename] {
        #if defined(GEODE_IS_MACOS) || defined(GEODE_IS_IOS)
            auto str = dict->saveRootSubDictToString();
            PlatformToolbox::saveAndEncryptStringToFile(str, filename.c_str(), "/data/data/com.robtopx.geometryjump/");
        #else
            dict->saveRootSubDictToCompressedFile(filename.c_str(), true);
        #endif
    }), [now, callback = std::move(callback)] mutable {
        callback();
        log::debug("Saving took {}", now.elapsed());
    });
}

class $modify(FAPlayLayer, PlayLayer) {
    struct Fields {
        std::shared_ptr<DS_Dictionary> m_dict = std::make_shared<DS_Dictionary>();
        int m_lastPercentage = 0;
        std::atomic_bool m_isSaving = false;
        std::atomic_bool m_isSavingLLM = false;
        bool m_isLoaded = false;
        bool m_didFinalSave = false;
        bool m_needsFullSave = false;
    };

    /**
     * Utils
     */
    void saveDictToFile() {
        if(m_fields->m_isSaving) return;
        auto GM = GameManager::get();
        GM->waitForSave(60.f);
        GM->m_isSaving = true;

        m_fields->m_isSaving = true;
        auto filename = GM->m_fileName;

        ::saveDictToFile(m_fields->m_dict, filename, [selfPtr = WeakRef(this), GM] {
            if(auto self = selfPtr.lock()) {
                modify_cast<FAPlayLayer*>(self.data())->m_fields->m_isSaving = false;
            }
            GM->saveFinished(true);
            GM->m_isSaving = false;
        });
    }

    void fullDictSave(float dt) {
        if(m_fields->m_didFinalSave) return;
        m_fields->m_needsFullSave = false;

        auto GM = GameManager::get();
        GM->waitForSave(60.f);

        log::debug("Triggering full save");

        if (m_fields->m_isSaving) {
            this->scheduleOnce(schedule_selector(FAPlayLayer::fullDictSave), 0.5f);
            return;
        }

        m_fields->m_didFinalSave = true;
        m_fields->m_dict = std::make_shared<DS_Dictionary>();
        
        GM->encodeDataTo(m_fields->m_dict.get());
        GM->didEncodeForSave();
        saveDictToFile();

        if(m_level->m_levelType == GJLevelType::Editor) {
            fullSaveLLM();
        }
    }

    void fullSaveLLM() {
        if(!s_saveLLM || m_fields->m_isSavingLLM) return;

        m_fields->m_isSavingLLM = true;
        auto now = asp::Instant::now();

        auto LLM = LocalLevelManager::get();
        LLM->waitForSave(60.f);
        LLM->m_isSaving = true;
        std::shared_ptr<DS_Dictionary> dict = std::make_shared<DS_Dictionary>();
        LLM->encodeDataTo(dict.get());
        LLM->didEncodeForSave();
        ::saveDictToFile(dict, LLM->m_fileName, [selfPtr = WeakRef(this), LLM] {
            if(auto self = selfPtr.lock()) {
                modify_cast<FAPlayLayer*>(self.data())->m_fields->m_isSavingLLM = false;
            }
            LLM->saveFinished(true);
            LLM->m_isSaving = false;
        });
    }

    /**
     * Hooks
     */

    void levelComplete() {   
        PlayLayer::levelComplete();

        this->scheduleOnce(schedule_selector(FAPlayLayer::fullDictSave), 10.f);
    }

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();

        m_fields->m_isLoaded = true;
        m_fields->m_lastPercentage = m_level->m_newNormalPercent2;
    }

    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        
        auto GM = GameManager::get();
        GM->encodeDataTo(m_fields->m_dict.get());

        return true;
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        PlayLayer::destroyPlayer(player, object);

        if(!m_fields->m_isLoaded || object == m_anticheatSpike) return;

        // triggers full save after an achievement unlock
        if(m_fields->m_needsFullSave) {
            fullDictSave(0);
            return;
        }

        // otherwise we only save progress relevant to the level so we don't cause lag
        if(m_level->m_newNormalPercent2 != m_fields->m_lastPercentage && !m_fields->m_isSaving) {
            auto start = asp::Instant::now();
            auto dict = m_fields->m_dict.get();

            auto GLM = GameLevelManager::get();
            auto GSM = GameStatsManager::get();

            GSM->preSaveGameStats();

            dict->removeKey("GS_value");
            dict->removeKey("GS_20");
            dict->setDictForKey("GS_value", GSM->m_playerStats);
            dict->setIntegerForKey("GS_20", GSM->m_bonusKey);

            dict->removeKey("GS_12");
            dict->removeKey("GS_15");
            dict->setDictForKey("GS_12", GSM->m_activeChallenges);
            dict->setDictForKey("GS_15", GSM->m_upcomingChallenges);

            switch(m_level->m_levelType) {
                case GJLevelType::Editor: {
                    fullSaveLLM();
                    break;
                }
                case GJLevelType::Main: {
                    dict->removeKey("GLM_01");
                    dict->setDictForKey("GLM_01", GLM->m_mainLevels);
                    dict->removeKey("GS_10");
                    dict->setDictForKey("GS_10", GSM->m_mainCurrencyScores);
                    break;
                }
                case GJLevelType::Saved: {
                    bool isGLM03 = GLM->m_onlineLevels->objectForKey(fmt::to_string(m_level->m_levelID.value()).c_str()) == m_level;
                    bool isGLM10 = GLM->m_dailyLevels->objectForKey(fmt::to_string(m_level->m_dailyID.value()).c_str()) == m_level;
                    bool isGLM16 = GLM->m_gauntletLevels->objectForKey(fmt::to_string(m_level->m_levelID.value()).c_str()) == m_level;
                    const char* dictKey = isGLM03 ? "GLM_03" : isGLM10 ? "GLM_10" : isGLM16 ? "GLM_16" : nullptr;
                    auto idKey = isGLM10 ? fmt::to_string(m_level->m_dailyID.value()) : fmt::to_string(m_level->m_levelID.value());
                    
                    if(!dictKey) break;

                    if(dict->stepIntoSubDictWithKey(dictKey)) {
                        dict->removeKey(idKey.c_str());
                        dict->setObjectForKey(idKey.c_str(), m_level);
                        dict->stepOutOfSubDict();
                    }

                    if(isGLM03) {
                        dict->removeKey("GS_7");
                        dict->setDictForKey("GS_7", GSM->m_onlineCurrencyScores);
                        dict->removeKey("GS_9");
                        dict->setDictForKey("GS_9", GSM->m_onlineStars);
                    } else if(isGLM10) {
                        dict->removeKey("GS_14");
                        dict->removeKey("GS_16");
                        dict->removeKey("GS_24");
                        dict->removeKey("GS_17");
                        dict->setDictForKey("GS_14", GSM->m_challengeDiamonds);
                        dict->setDictForKey("GS_16", GSM->m_timelyCurrencyScores);
                        dict->setDictForKey("GS_24", GSM->m_timelyDiamondScores);
                        dict->setDictForKey("GS_17", GSM->m_timelyStars);
                    } else if(isGLM16) {
                        dict->removeKey("GS_18");
                        dict->removeKey("GS_23");
                        dict->setDictForKey("GS_18", GSM->m_gauntletDiamondScores);
                        dict->setDictForKey("GS_23", GSM->m_gauntletCurrencyScores);
                    }
                    break;
                }
                default:
                    log::warn("Unknown level type, not saving progress");
                    break;
            }

            log::debug("Initializing save took {}", start.elapsed());
            saveDictToFile();

            m_fields->m_lastPercentage = m_level->m_newNormalPercent2;
        }
    }
};

// to avoid an annoying lag spike from double saving, we skip the quick save
// that happens in EndLevelLayer::onMenu, we save in levelComplete anyway,
// so no progress is lost
static bool g_shouldSkipQuickSave = false;
class $modify(GManager) {
    bool save(bool async) {
        if(g_shouldSkipQuickSave) return true;
        
        return GManager::save(async);
    }
};

class $modify(EndLevelLayer) {
    void onMenu(CCObject* sender) {
        g_shouldSkipQuickSave = true;
        EndLevelLayer::onMenu(sender);
        auto pl = modify_cast<FAPlayLayer*>(PlayLayer::get());
        if(pl) {
            pl->fullDictSave(0);
        }
        g_shouldSkipQuickSave = false;
    }

    void onReplay(CCObject* sender) {
        auto pl = modify_cast<FAPlayLayer*>(PlayLayer::get());
        if(pl) {
            pl->fullDictSave(0);
        }
        EndLevelLayer::onReplay(sender);
    }
};

class $modify(GameManager) {
    void completedAchievement(std::string key) {
        GameManager::completedAchievement(key);

        if(auto pl = modify_cast<FAPlayLayer*>(PlayLayer::get())) {
            pl->m_fields->m_needsFullSave = true;
        }
    }
};

class $modify(ChallengesPage) {
    void claimItem(ChallengeNode* node, GJChallengeItem* item, CCPoint position) {
        ChallengesPage::claimItem(node, item, position);

        if(auto pl = modify_cast<FAPlayLayer*>(PlayLayer::get())) {
            pl->m_fields->m_needsFullSave = true;
        }
    }
};

class $modify(RewardUnlockLayer) {
    void onClose(CCObject* sender) {
        RewardUnlockLayer::onClose(sender);

        if(auto pl = modify_cast<FAPlayLayer*>(PlayLayer::get())) {
            pl->m_fields->m_needsFullSave = true;
        }
    }
};