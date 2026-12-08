#pragma once

#include "ITrackpadGesture.hpp"

#include "../../../../desktop/DesktopTypes.hpp"

class CResizeTrackpadGesture : public ITrackpadGesture {
  public:
    CResizeTrackpadGesture()          = default;
    virtual ~CResizeTrackpadGesture() = default;

    virtual void begin(const ITrackpadGesture::STrackpadGestureBegin& e);
    virtual void update(const ITrackpadGesture::STrackpadGestureUpdate& e);
    virtual void end(const ITrackpadGesture::STrackpadGestureEnd& e);
    virtual void cancel() override;

  private:
    PHLWINDOWREF m_window;
};
