#pragma once

#include "ITrackpadGesture.hpp"
#include "../../../../config/lua/LuaRef.hpp"

class CLuaFunctionGesture : public ITrackpadGesture {
  public:
    explicit CLuaFunctionGesture(Config::Lua::CLuaRef&& fn);
    CLuaFunctionGesture(Config::Lua::CLuaRef&& start, Config::Lua::CLuaRef&& update, Config::Lua::CLuaRef&& end);
    virtual ~CLuaFunctionGesture() = default;

    virtual void begin(const ITrackpadGesture::STrackpadGestureBegin& e) override;
    virtual void update(const ITrackpadGesture::STrackpadGestureUpdate& e) override;
    virtual void end(const ITrackpadGesture::STrackpadGestureEnd& e) override;
    virtual void cancel() override;

  private:
    enum class eGestureKind : uint8_t {
        NONE = 0,
        SWIPE,
        PINCH,
        HOLD,
    };

    Config::Lua::CLuaRef      m_luaStartFn;
    Config::Lua::CLuaRef      m_luaUpdateFn;
    Config::Lua::CLuaRef      m_luaEndFn;
    bool                      m_legacyEndOnly = false;
    bool                      m_active        = false;
    eTrackpadGestureDirection m_lastDirection = TRACKPAD_GESTURE_DIR_NONE;
    eGestureKind              m_lastKind      = eGestureKind::NONE;
};
