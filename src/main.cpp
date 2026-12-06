#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <filesystem>
#include <fstream>
#include <chrono>

using namespace geode::prelude;

class $modify(GiftPlayLayer, PlayLayer) {
    struct Fields {
        std::chrono::steady_clock::time_point lastCheck = std::chrono::steady_clock::now();
        int lastReset = -1;
        float lastSpeed = 1.f;
    };

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);

        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_fields->lastCheck).count();
        if (ms < 150) return; // controlla il file ~6 volte al secondo
        m_fields->lastCheck = now;

        auto path = std::filesystem::temp_directory_path() / "gd_live_state.txt";
        std::ifstream in(path);
        if (!in) return;

        float speed = 1.f;
        int resetCounter = 0;
        if (!(in >> speed >> resetCounter)) return;

        if (speed != m_fields->lastSpeed) {
            CCDirector::get()->getScheduler()->setTimeScale(speed);
            m_fields->lastSpeed = speed;
        }

        // Al primo giro memorizza il contatore, poi resetta solo quando cambia
        if (m_fields->lastReset == -1) {
            m_fields->lastReset = resetCounter;
        } else if (resetCounter != m_fields->lastReset) {
            m_fields->lastReset = resetCounter;
            this->resetLevel();
        }
    }

    void onQuit() {
        CCDirector::get()->getScheduler()->setTimeScale(1.f); // esci dal livello = velocità normale
        PlayLayer::onQuit();
    }
};
