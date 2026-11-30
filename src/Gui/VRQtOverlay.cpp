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

#include "PreCompiled.h"

#if BUILD_OPENXR

#include "VRQtOverlay.h"

#include "MainWindow.h"

#include <QApplication>
#include <QDockWidget>
#include <QWidget>
#include <QPainter>
#include <QImage>
#include <QElapsedTimer>
#include <QMatrix4x4>
#include <QQuaternion>
#include <QOpenGLContext>
#include <QOpenGLFramebufferObject>
#include <QOpenGLPaintDevice>

#include <Inventor/nodes/SoFrustumCamera.h>

// legacy GL for the quad draw (the XR context is a compatibility profile)
#include <QOpenGLWidget>

using namespace Gui;

VRQtOverlay::~VRQtOverlay()
{
    clear();
}

void VRQtOverlay::releaseGL()
{
    // FBOs must be destroyed with their owning context current (caller ensures that)
    for (auto& o : overlays) {
        delete o.fbo;
        o.fbo = nullptr;
    }
}

QStringList VRQtOverlay::dockNames() const
{
    QStringList names;
    QMainWindow* mw = Gui::getMainWindow();
    if (!mw) {
        return names;
    }
    const auto docks = mw->findChildren<QDockWidget*>();
    for (const QDockWidget* d : docks) {
        if (!d->objectName().isEmpty()) {
            names << d->objectName();
        }
    }
    return names;
}

int VRQtOverlay::add(const QString& objectName)
{
    QMainWindow* mw = Gui::getMainWindow();
    if (!mw) {
        return -1;
    }
    QDockWidget* dock = mw->findChild<QDockWidget*>(objectName);
    QWidget* widget = dock ? dock->widget() : mw->findChild<QWidget*>(objectName);
    if (!widget) {
        return -1;
    }
    Overlay o;
    o.name = objectName;
    o.dock = dock;
    o.widget = widget;
    overlays.push_back(o);
    return static_cast<int>(overlays.size()) - 1;
}

void VRQtOverlay::remove(int index)
{
    if (index < 0 || index >= static_cast<int>(overlays.size())) {
        return;
    }
    delete overlays[index].fbo;  // GL context must be current (releaseGL path)
    overlays[index].fbo = nullptr;
    overlays.erase(overlays.begin() + index);
}

void VRQtOverlay::clear()
{
    for (auto& o : overlays) {
        delete o.fbo;
        o.fbo = nullptr;
    }
    overlays.clear();
}

void VRQtOverlay::setVisible(int index, bool visible)
{
    if (index >= 0 && index < static_cast<int>(overlays.size())) {
        overlays[index].visible = visible;
    }
}

bool VRQtOverlay::isVisible(int index) const
{
    return index >= 0 && index < static_cast<int>(overlays.size())
           && overlays[index].visible;
}

void VRQtOverlay::setPose(int index, const SbVec3f& pos, const SbRotation& rot, float w, float h)
{
    if (index >= 0 && index < static_cast<int>(overlays.size())) {
        overlays[index].pos = pos;
        overlays[index].rot = rot;
        overlays[index].w = w;
        overlays[index].h = h;
    }
}

bool VRQtOverlay::pick(int index, const SbVec3f& origin, const SbVec3f& direction,
                       float& u, float& v, SbVec3f& point) const
{
    if (index < 0 || index >= static_cast<int>(overlays.size())) {
        return false;
    }
    const Overlay& o = overlays[index];
    if (!o.visible) {
        return false;
    }
    // transform the ray into the quad's local space (quad lies in z=0 plane)
    SbRotation inv = o.rot.inverse();
    SbVec3f rel = origin - o.pos;
    SbVec3f oLocal, dLocal;
    inv.multVec(rel, oLocal);
    inv.multVec(direction, dLocal);
    if (std::abs(dLocal[2]) < 1e-9f) {
        return false;
    }
    float t = -oLocal[2] / dLocal[2];
    if (t < 0.0f) {
        return false;
    }
    float x = oLocal[0] + t * dLocal[0];
    float y = oLocal[1] + t * dLocal[1];
    if (std::abs(x) > o.w / 2.0f || std::abs(y) > o.h / 2.0f) {
        return false;
    }
    u = (x + o.w / 2.0f) / o.w;
    v = 1.0f - (y + o.h / 2.0f) / o.h;  // Qt orientation: v from top
    point = origin + direction * t;
    return true;
}

void VRQtOverlay::renderPending()
{
    // throttle: widget content rarely changes, render at most ~10 Hz and
    // only while at least one overlay is visible
    bool anyVisible = false;
    for (const auto& o : overlays) {
        if (o.visible && o.widget) {
            anyVisible = true;
            break;
        }
    }
    if (!anyVisible) {
        return;
    }
    static QElapsedTimer timer;
    if (!timer.isValid()) {
        timer.start();
    }
    if (timer.elapsed() < 100 && lastRenderMs != 0) {
        return;
    }
    timer.restart();
    lastRenderMs = timer.elapsed();

    QOpenGLContext* ctx = QOpenGLContext::currentContext();
    if (!ctx) {
        return;
    }
    for (auto& o : overlays) {
        if (!o.visible || !o.widget) {
            continue;
        }
        const QSize size = o.widget->size();
        if (size.isEmpty()) {
            continue;
        }
        // (re)create the FBO when the widget size changed; it must be created
        // with the current (offscreen XR) context
        if (!o.fbo || o.fbo->size() != size) {
            delete o.fbo;
            QOpenGLFramebufferObjectFormat fmt;
            fmt.setAttachment(QOpenGLFramebufferObject::CombinedDepthStencil);
            o.fbo = new QOpenGLFramebufferObject(size, fmt);
        }
        if (!o.fbo->bind()) {
            continue;
        }
        // GPU rasterization of the widget straight into the FBO
        QOpenGLPaintDevice device(size);
        QPainter painter(&device);
        o.widget->render(&painter, QPoint(0, 0));
        // QComboBox et al. are separate popup windows: render them on top
        const auto tops = QApplication::topLevelWidgets();
        for (QWidget* w : tops) {
            if (w->isVisible() && w->windowType() == Qt::Popup) {
                const QPoint pos = o.widget->mapFromGlobal(w->mapToGlobal(w->rect().topLeft()));
                w->render(&painter, pos);
            }
        }
        painter.end();
        o.fbo->release();
    }
}

void VRQtOverlay::drawEye(SoFrustumCamera* camera)
{
    if (!camera) {
        return;
    }
    bool any = false;
    for (const auto& o : overlays) {
        if (o.visible && o.fbo) {
            any = true;
            break;
        }
    }
    if (!any) {
        return;
    }

    // projection from the eye's frustum camera (fields are at the near plane)
    QMatrix4x4 proj;
    proj.setToIdentity();
    const float nearD = camera->nearDistance.getValue();
    const float farD = camera->farDistance.getValue();
    proj.frustum(camera->left.getValue(), camera->right.getValue(),
                 camera->bottom.getValue(), camera->top.getValue(), nearD, farD);

    // view = inverse of the camera's world transform
    const SbVec3f cp = camera->position.getValue();
    const SbVec4f cq = camera->orientation.getValue().getValue();
    QMatrix4x4 camWorld;
    camWorld.translate(cp[0], cp[1], cp[2]);
    camWorld.rotate(QQuaternion(cq[3], cq[0], cq[1], cq[2]));
    QMatrix4x4 view = camWorld.inverted();

    QOpenGLContext::currentContext()->functions()->glUseProgram(0);
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glLoadMatrixf(proj.constData());
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();
    glLoadMatrixf(view.constData());

    glEnable(GL_TEXTURE_2D);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_FRAMEBUFFER_SRGB);  // texture already holds sRGB values
    glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

    for (const auto& o : overlays) {
        if (!o.visible || !o.fbo) {
            continue;
        }
        QMatrix4x4 model;
        model.translate(o.pos[0], o.pos[1], o.pos[2]);
        const SbVec4f q = o.rot.getValue();
        model.rotate(QQuaternion(q[3], q[0], q[1], q[2]));

        glBindTexture(GL_TEXTURE_2D, o.fbo->texture());
        glPushMatrix();
        glMultMatrixf(model.constData());
        const float hw = o.w / 2.0f;
        const float hh = o.h / 2.0f;
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex3f(-hw, -hh, 0.0f);
        glTexCoord2f(1.0f, 0.0f); glVertex3f(hw, -hh, 0.0f);
        glTexCoord2f(1.0f, 1.0f); glVertex3f(hw, hh, 0.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex3f(-hw, hh, 0.0f);
        glEnd();
        glPopMatrix();
    }

    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_BLEND);
    glEnable(GL_FRAMEBUFFER_SRGB);
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_MODELVIEW);
}

#endif  // BUILD_OPENXR
