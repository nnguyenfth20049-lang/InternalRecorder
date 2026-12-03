#include "RecorderManager.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>

using namespace geode::prelude;

// ------------------------------------------------------------ Badge REC

class RecIndicator : public CCNode {
protected:
    CCLabelBMFont* m_label = nullptr;
    CCDrawNode* m_dot = nullptr;
    bool m_blink = true;
    int m_lastSecond = -1;

    bool init() override {
        if (!CCNode::init()) return false;

        m_dot = CCDrawNode::create();
        m_dot->drawDot({0.f, 0.f}, 4.5f, ccColor4F{1.f, 0.1f, 0.1f, 1.f});
        this->addChild(m_dot);

        m_label = CCLabelBMFont::create("REC 00:00", "bigFont.fnt");
        m_label->setScale(0.3f);
        m_label->setAnchorPoint({0.f, 0.5f});
        m_label->setPosition({9.f, 0.f});
        m_label->setOpacity(200);
        this->addChild(m_label);

        auto winSize = CCDirector::get()->getWinSize();
        this->setPosition({10.f, winSize.height - 12.f});
        this->setID("rec-indicator"_spr);

        this->schedule(schedule_selector(RecIndicator::tick), 0.5f);
        this->tick(0.f);
        return true;
    }

public:
    static RecIndicator* create() {
        auto* ret = new RecIndicator();
        if (ret && ret->init()) {
            ret->autorelease();
            return ret;
        }
        CC_SAFE_DELETE(ret);
        return nullptr;
    }

    void tick(float) {
        auto& manager = RecorderManager::get();
        bool show = Mod::get()->getSettingValue<bool>("show-indicator") && manager.isRecording();
        this->setVisible(show);
        if (!show) return;

        m_blink = !m_blink;
        m_dot->setVisible(m_blink);

        int sec = static_cast<int>(manager.elapsedSeconds());
        if (sec != m_lastSecond) {
            m_lastSecond = sec;
            m_label->setString(fmt::format("REC {:02}:{:02}", sec / 60, sec % 60).c_str());
        }
    }
};

// ------------------------------------------------------------ Nút Export

static void exportFromUI() {
    auto* pl = PlayLayer::get();
    if (!pl || !pl->m_level) {
        Notification::create("Không tìm thấy level đang chơi.", NotificationIcon::Error)->show();
        return;
    }
    std::string levelName = pl->m_level->m_levelName;
    int percent = pl->getCurrentPercentInt();
    RecorderManager::get().requestExport(levelName, percent);
}

static CCMenuItemSpriteExtra* makeExportButton() {
    auto* spr = ButtonSprite::create("Export Video", 90, true, "bigFont.fnt", "GJ_button_01.png", 28.f, 0.5f);
    auto* btn = CCMenuItemExt::createSpriteExtra(spr, [](CCMenuItemSpriteExtra*) { exportFromUI(); });
    btn->setID("export-video-button"_spr);
    return btn;
}

// Chèn nút vào menu có sẵn theo Node ID; nếu không có thì tự tạo menu riêng.
static void addExportButton(CCNode* parent, CCNode* existingMenu, CCPoint fallbackPos) {
    auto* btn = makeExportButton();
    if (existingMenu) {
        existingMenu->addChild(btn);
        existingMenu->updateLayout();
        return;
    }
    auto* menu = CCMenu::create();
    menu->setID("export-video-menu"_spr);
    menu->setPosition(fallbackPos);
    menu->addChild(btn);
    btn->setPosition({0.f, 0.f});
    parent->addChild(menu, 100);
}

// ------------------------------------------------------------ Hooks

class $modify(RecEGLView, CCEGLView) {
    // Capture phải xảy ra TRƯỚC swap, khi back buffer còn hợp lệ.
    void swapBuffers() {
        auto size = this->getFrameSize();
        RecorderManager::get().onFrame(static_cast<int>(size.width), static_cast<int>(size.height));
        CCEGLView::swapBuffers();
    }
};

class $modify(RecPlayLayer, PlayLayer) {
    struct Fields {
        Ref<RecIndicator> m_indicator;
    };

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

        RecorderManager::get().onLevelEnter();

        if (auto* indicator = RecIndicator::create()) {
            m_fields->m_indicator = indicator;
            this->addChild(indicator, 1000);
        }
        return true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        RecorderManager::get().onReset();
    }

    void onQuit() {
        RecorderManager::get().onQuit();
        PlayLayer::onQuit();
    }
};

class $modify(RecPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto winSize = CCDirector::get()->getWinSize();
        addExportButton(this, this->getChildByID("right-button-menu"), {winSize.width - 70.f, 22.f});
    }
};

class $modify(RecEndLevelLayer, EndLevelLayer) {
    void customSetup() {
        EndLevelLayer::customSetup();
        CCNode* menu = m_mainLayer ? m_mainLayer->getChildByID("button-menu") : nullptr;
        auto winSize = CCDirector::get()->getWinSize();
        addExportButton(m_mainLayer ? static_cast<CCNode*>(m_mainLayer) : this, menu,
                        {winSize.width / 2.f, winSize.height / 2.f - 125.f});
    }
};
