// SPDX-License-Identifier: LGPL-2.1-or-later
/****************************************************************************
 *                                                                          *
 *   Copyright (c) 2026 FreeCAD Developers                                 *
 *                                                                          *
 *   This file is part of the FreeCAD CAx development system.              *
 *                                                                          *
 *   This program is free software; you can redistribute it and/or modify *
 *   under the terms of the GNU Lesser General Public License (GPL) as    *
 *   published by the Free Software Foundation; either version 2 of the    *
 *   License, or (at your option) any later version.                       *
 *   See the LICENSE file in the root of this distribution for details.     *
 *                                                                          *
 ***************************************************************************/

#ifndef GUI_VRQTOVERLAY_H
#define GUI_VRQTOVERLAY_H

#if BUILD_OPENXR

#include <QString>
#include <QStringList>
#include <vector>

#include <Inventor/SbVec3f.h>
#include <Inventor/SbRotation.h>

class QDockWidget;
class QWidget;
class QOpenGLFramebufferObject;
class SoFrustumCamera;

namespace Gui {

/**
 * @brief Renders Qt dock widgets (tree view, task panel, ...) into OpenGL
 * textures and draws them as posed quads inside the XR scene -- all in C++
 * for maximum performance.
 *
 * The widget is rendered with QPainter on a QOpenGLPaintDevice bound to an
 * FBO (GPU rasterization, no QImage/SoSFImage round trip), throttled to
 * ~10 Hz and only while visible. The resulting texture is drawn as a
 * depth-tested quad per eye in CoinXRWidget::renderXrFrame() using the eye
 * camera's frustum. Picking is a ray-quad intersection (pick()) returning
 * texture coordinates in Qt orientation for click projection.
 *
 * Controlled from Python (Mod/VR/qtwidgets.py) through the Gui.VR binding.
 */
class VRQtOverlay
{
public:
    VRQtOverlay() = default;
    ~VRQtOverlay();

    // GL resources (FBOs) belong to the offscreen XR context: release them
    // while that context is current.
    void releaseGL();

    QStringList dockNames() const;
    int add(const QString& objectName);          // returns overlay index or -1
    void remove(int index);
    void clear();
    int count() const { return static_cast<int>(overlays.size()); }

    void setVisible(int index, bool visible);
    bool isVisible(int index) const;
    // pose of the quad in scene space; w/h in meters (widget pixel size * 0.001)
    void setPose(int index, const SbVec3f& pos, const SbRotation& rot, float w, float h);

    // ray-quad intersection; u/v in Qt orientation (v from top), point in scene space
    bool pick(int index, const SbVec3f& origin, const SbVec3f& direction,
              float& u, float& v, SbVec3f& point) const;

    // Called from CoinXRWidget::renderXrFrame() with the XR offscreen context
    // current: re-renders visible widgets into their FBOs (throttled).
    void renderPending();
    // Draws all visible overlay quads for one eye; camera = the eye's frustum
    // camera (view/projection are derived from it). GL context must be current.
    void drawEye(SoFrustumCamera* camera);

private:
    struct Overlay {
        QString name;
        QDockWidget* dock = nullptr;
        QWidget* widget = nullptr;
        QOpenGLFramebufferObject* fbo = nullptr;
        bool visible = false;
        SbVec3f pos;
        SbRotation rot;
        float w = 0.2f;
        float h = 0.2f;
    };
    std::vector<Overlay> overlays;
    qint64 lastRenderMs = 0;  // throttle: render at most every 100 ms
};

}  // namespace Gui

#endif  // BUILD_OPENXR

#endif  // GUI_VRQTOVERLAY_H
