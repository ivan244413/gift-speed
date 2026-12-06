#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>

using namespace geode::prelude;

// ---------------- Stato condiviso ----------------
namespace GS {
    inline bool enabled = true;      // pulsante verde/grigio nel menu pausa
    inline float speed = 1.f;        // velocità attuale
    inline int pendingResets = 0;    // reset del livello da eseguire

    // sincronizzazione con lo script Python
    inline bool haveSync = false;
    inline double lastCum = 0.0;
    inline int lastResetCounter = 0;
    inline long long lastSession = 0;

    // stato della votazione (letto dal file scritto da Python)
    inline bool pollActive = false;
    inline long long pollEndMs = 0;
    inline int pollFast = 0;
    inline int pollSlow = 0;
    inline long long localPollStartMs = 0;   // quando hai premuto L

    // HUD: ultimo regalo e barra dei like (letti dal file di Python)
    inline int likeBuf = 0;
    inline int likeStep = 500;
    inline std::string giftText;

    // velocità realmente applicata (1.0 se la mod è spenta o non sei in un livello)
    inline bool inLevel = false;
    inline float multiplier() {
        return (enabled && inLevel) ? speed : 1.f;
    }

    // musica: stessa tecnica degli speedhack (pitch del canale master FMOD)
    inline void setMusicPitch(float pitch) {
        if (auto engine = FMODAudioEngine::sharedEngine()) {
            if (engine->m_system) {
                FMOD::ChannelGroup* master = nullptr;
                engine->m_system->getMasterChannelGroup(&master);
                if (master) master->setPitch(pitch);
            }
        }
    }

    inline void setSpeed(float v) {
        speed = std::clamp(v, 0.1f, 5.f);
    }

    inline void addDelta(float d) {
        speed = std::clamp(speed + d, 0.1f, 5.f);
        speed = std::round(speed * 100.f) / 100.f;
    }
    inline void requestReset() { pendingResets++; }

    // Chiede allo script Python di avviare la votazione (scrive un numero sempre diverso nel file)
    inline void requestPoll() {
        auto path = std::filesystem::temp_directory_path() / "gd_live_cmd.txt";
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::ofstream out(path, std::ios::trunc);
        out << ms;

        // mostra subito la classifica (poi Python la aggiorna con i voti veri)
        pollActive = true;
        pollEndMs = ms + 30000;
        pollFast = 0;
        pollSlow = 0;
        localPollStartMs = ms;
    }
}

// ---------------- Livello: scritta velocità, file TikTok, reset ----------------
class $modify(GiftPlayLayer, PlayLayer) {
    struct Fields {
        CCLabelBMFont* label = nullptr;
        CCLabelBMFont* giftLabel = nullptr;
        CCLayerColor* barFill = nullptr;
        CCLabelBMFont* barLabel = nullptr;
        CCLayerColor* barBg = nullptr;
        std::string lastGiftShown;
        std::string lastBarShown;
        CCLabelBMFont* pollHeader = nullptr;
        CCLabelBMFont* pollScores = nullptr;
        std::string lastPollText;
        float appliedScale = -1.f;
        bool wasEnabled = true;
        std::chrono::steady_clock::time_point lastCheck = std::chrono::steady_clock::now();
    };

    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        GS::inLevel = true;

        auto win = CCDirector::get()->getWinSize();
        auto label = CCLabelBMFont::create("Speed: x1.00", "bigFont.fnt");
        label->setScale(0.45f);
        label->setPosition({win.width / 2.f, win.height - 12.f});
        label->setID("gift-speed-label");
        label->setZOrder(100);
        m_uiLayer->addChild(label);
        m_fields->label = label;

        // --- Ultimo regalo: sotto la velocità ---
        auto gift = CCLabelBMFont::create("", "bigFont.fnt");
        gift->setScale(0.32f);
        gift->setPosition({win.width / 2.f, win.height - 28.f});
        gift->setID("gift-last-gift");
        gift->setZOrder(100);
        gift->setVisible(false);
        m_uiLayer->addChild(gift);
        m_fields->giftLabel = gift;

        // --- Barra obiettivo like: in basso al centro ---
        const float barW = 170.f, barH = 7.f;
        auto bg = CCLayerColor::create({0, 0, 0, 150}, barW, barH);
        bg->setPosition({win.width / 2.f - barW / 2.f, 10.f});
        bg->setZOrder(100);
        bg->setID("gift-bar-bg");
        m_uiLayer->addChild(bg);
        m_fields->barBg = bg;

        auto fill = CCLayerColor::create({90, 220, 90, 255}, 1.f, barH);
        fill->setPosition({win.width / 2.f - barW / 2.f, 10.f});
        fill->setZOrder(101);
        fill->setID("gift-bar-fill");
        m_uiLayer->addChild(fill);
        m_fields->barFill = fill;

        auto barText = CCLabelBMFont::create("Obiettivo like: 0/500", "bigFont.fnt");
        barText->setScale(0.3f);
        barText->setPosition({win.width / 2.f, 24.f});
        barText->setZOrder(101);
        barText->setID("gift-bar-label");
        m_uiLayer->addChild(barText);
        m_fields->barLabel = barText;

        // --- Votazione: in alto a destra (visibile solo durante il voto) ---
        auto header = CCLabelBMFont::create("Scrivi in chat:\n+ / veloce\n- / lento", "bigFont.fnt");
        header->setScale(0.3f);
        header->setAnchorPoint({1.f, 1.f});
        header->setAlignment(kCCTextAlignmentRight);
        header->setPosition({win.width - 8.f, win.height - 8.f});
        header->setID("gift-poll-header");
        header->setZOrder(100);
        header->setVisible(false);
        m_uiLayer->addChild(header);
        m_fields->pollHeader = header;

        float scoresY = win.height - 8.f - header->getContentSize().height * header->getScale() - 5.f;
        auto scores = CCLabelBMFont::create("VELOCE: 0\nLENTO: 0\nTempo: 30s", "bigFont.fnt");
        scores->setScale(0.4f);
        scores->setAnchorPoint({1.f, 1.f});
        scores->setAlignment(kCCTextAlignmentRight);
        scores->setPosition({win.width - 8.f, scoresY});
        scores->setID("gift-poll-scores");
        scores->setZOrder(100);
        scores->setVisible(false);
        m_uiLayer->addChild(scores);
        m_fields->pollScores = scores;
    }

    void readPollFile() {
        auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        int active = 0, fast = 0, slow = 0;
        long long endMs = 0;
        bool ok = false;
        {
            auto path = std::filesystem::temp_directory_path() / "gd_live_poll.txt";
            std::ifstream in(path);
            ok = static_cast<bool>(in >> active >> endMs >> fast >> slow);
        }

        if (ok && active != 0 && endMs > nowMs) {
            GS::pollActive = true;
            GS::pollEndMs = endMs;
            GS::pollFast = fast;
            GS::pollSlow = slow;
        } else if (nowMs - GS::localPollStartMs > 3000) {
            // dopo 3s dalla pressione di L, se Python non ha una votazione attiva, nascondi
            GS::pollActive = false;
        }
    }

    void readHudFile() {
        auto path = std::filesystem::temp_directory_path() / "gd_live_hud.txt";
        std::ifstream in(path);
        if (!in) return;
        int buf = 0, step = 500;
        long long seq = 0;
        if (!(in >> buf >> step >> seq)) return;
        std::string rest, text;
        std::getline(in, rest);   // fine della prima riga
        std::getline(in, text);   // testo dell'ultimo regalo
        GS::likeBuf = buf;
        GS::likeStep = step > 0 ? step : 500;
        GS::giftText = text;
    }

    void updateGiftHud() {
        bool on = GS::enabled;

        if (m_fields->giftLabel) {
            bool show = on && !GS::giftText.empty();
            m_fields->giftLabel->setVisible(show);
            if (show && GS::giftText != m_fields->lastGiftShown) {
                m_fields->lastGiftShown = GS::giftText;
                m_fields->giftLabel->setString(GS::giftText.c_str());
            }
        }

        if (m_fields->barBg && m_fields->barFill && m_fields->barLabel) {
            m_fields->barBg->setVisible(on);
            m_fields->barLabel->setVisible(on);
            float frac = std::clamp(static_cast<float>(GS::likeBuf) / static_cast<float>(GS::likeStep), 0.f, 1.f);
            auto text = fmt::format("Obiettivo like: {}/{}", GS::likeBuf, GS::likeStep);
            if (text != m_fields->lastBarShown) {
                m_fields->lastBarShown = text;
                m_fields->barLabel->setString(text.c_str());
                m_fields->barFill->setContentSize({170.f * frac, 7.f});
            }
            m_fields->barFill->setVisible(on && frac > 0.f);
        }
    }

    void updatePollHud() {
        bool show = false;
        int secs = 0;
        if (GS::enabled && GS::pollActive) {
            auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            long long left = GS::pollEndMs - nowMs;
            if (left > 0) {
                show = true;
                secs = static_cast<int>(std::ceil(left / 1000.0));
            }
        }
        if (m_fields->pollHeader) m_fields->pollHeader->setVisible(show);
        if (m_fields->pollScores) m_fields->pollScores->setVisible(show);
        if (show && m_fields->pollScores) {
            auto text = fmt::format("VELOCE: {}\nLENTO: {}\nTempo: {}s", GS::pollFast, GS::pollSlow, secs);
            if (text != m_fields->lastPollText) {
                m_fields->lastPollText = text;
                m_fields->pollScores->setString(text.c_str());
            }
        }
    }

    void pollTikTokFile() {
        auto path = std::filesystem::temp_directory_path() / "gd_live_state.txt";
        std::ifstream in(path);
        if (!in) return;

        double cum = 0.0;
        int resetCounter = 0;
        long long session = 0;
        if (!(in >> cum >> resetCounter >> session)) return;

        // primo contatto, o lo script è stato riavviato: allinea senza applicare
        if (!GS::haveSync || session != GS::lastSession) {
            GS::haveSync = true;
            GS::lastSession = session;
            GS::lastCum = cum;
            GS::lastResetCounter = resetCounter;
            return;
        }

        double delta = cum - GS::lastCum;
        if (GS::enabled && std::abs(delta) > 0.0001) {
            GS::addDelta(static_cast<float>(delta));
        }
        if (GS::enabled && resetCounter > GS::lastResetCounter) {
            GS::pendingResets += resetCounter - GS::lastResetCounter;
        }
        GS::lastCum = cum;
        GS::lastResetCounter = resetCounter;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);

        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_fields->lastCheck).count();
        if (ms >= 150) {
            m_fields->lastCheck = now;
            pollTikTokFile();
            readPollFile();
            readHudFile();
            updatePollHud();
            updateGiftHud();
        }

        // velocità effettiva (1.0 se la mod è disattivata)
        float effective = GS::enabled ? GS::speed : 1.f;
        if (effective != m_fields->appliedScale) {
            m_fields->appliedScale = effective;
            if (m_fields->label) {
                m_fields->label->setString(fmt::format("Speed: x{:.2f}", effective).c_str());
            }
        }

        // musica alla stessa velocità (ogni frame, così non torna indietro da sola)
        GS::setMusicPitch(effective);

        if (m_fields->label) {
            m_fields->label->setVisible(GS::enabled);
        }

        if (GS::pendingResets > 0) {
            GS::pendingResets = 0;
            this->resetLevel();
        }
    }

    void onQuit() {
        GS::inLevel = false;
        GS::setMusicPitch(1.f);
        PlayLayer::onQuit();
    }
};

// ---------------- Velocità del gioco ----------------
class $modify(GiftScheduler, CCScheduler) {
    void update(float dt) {
        CCScheduler::update(dt * GS::multiplier());
    }
};

// ---------------- Tasti T / Y / U / I / P / L ----------------
class $modify(GiftKeys, CCKeyboardDispatcher) {
    bool dispatchKeyboardMSG(enumKeyCodes key, bool down, bool repeat, double timestamp) {
        if (down && !repeat && GS::enabled && GS::inLevel) {
            switch (key) {
                case KEY_T: GS::addDelta(+0.05f); break; // rosa
                case KEY_Y: GS::addDelta(-0.05f); break; // GG
                case KEY_U: GS::addDelta(+0.10f); break; // rosa da 10
                case KEY_I: GS::addDelta(-0.10f); break; // pass viaggio
                case KEY_P: GS::requestReset();   break; // ciambella
                case KEY_L: GS::requestPoll();    break; // avvia la votazione (30s)
                // tasti di prova / emergenza
                case KEY_Two:   GS::setSpeed(2.0f); break; // 2 = velocità x2.00 (per vedere che funziona)
                case KEY_Three: GS::setSpeed(0.5f); break; // 3 = velocità x0.50
                case KEY_Zero:  GS::setSpeed(1.0f); break; // 0 = torna a x1.00
                default: break;
            }
        }
        return CCKeyboardDispatcher::dispatchKeyboardMSG(key, down, repeat, timestamp);
    }
};

// ---------------- Pulsante ON/OFF nel menu pausa (in basso a sinistra) ----------------
class $modify(GiftPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto spr = CCSprite::createWithSpriteFrameName("GJ_button_01.png");
        spr->setScale(0.6f);
        spr->setColor(GS::enabled ? ccColor3B{255, 255, 255} : ccColor3B{110, 110, 110});

        auto btn = CCMenuItemExt::createSpriteExtra(spr, [spr](CCObject*) {
            GS::enabled = !GS::enabled;
            spr->setColor(GS::enabled ? ccColor3B{255, 255, 255} : ccColor3B{110, 110, 110});
        });
        btn->setPosition({28.f, 28.f});

        auto text = CCLabelBMFont::create("Gift Speed", "bigFont.fnt");
        text->setScale(0.3f);
        text->setPosition({28.f, 52.f});

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        menu->addChild(btn);
        this->addChild(menu);
        this->addChild(text);
    }
};
