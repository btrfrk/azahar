// Copyright 2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

#include <algorithm>
#include <QCheckBox>
#include <QGroupBox>
#include <QIcon>
#include <QLabel>
#include <QMessageBox>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include "citra_qt/configuration/configure_network.h"
#include "citra_qt/uisettings.h"
#include "ui_configure_network.h"

ConfigureWeb::ConfigureWeb(QWidget* parent)
    : QWidget(parent), ui(std::make_unique<Ui::ConfigureWeb>()) {
    ui->setupUi(this);

#ifndef ENABLE_DISCORD_RPC
    ui->discord_group->setEnabled(false);
#endif
#ifndef ENABLE_WEB_SERVICE
    ui->web_api_url_lineedit->setEnabled(false);
    ui->token_lineedit->setEnabled(false);
#endif
#ifdef ENABLE_NETWORK_STREAMING
    touch_screen_group = new QGroupBox(this);
    auto* group_layout = new QVBoxLayout(touch_screen_group);
    toggle_touch_screen_streaming = new QCheckBox(touch_screen_group);
    touch_screen_hint = new QLabel(touch_screen_group);
    touch_screen_hint->setWordWrap(true);
    group_layout->addWidget(toggle_touch_screen_streaming);
    group_layout->addWidget(touch_screen_hint);
    const int insert_idx = std::max(0, ui->verticalLayout->count() - 1);
    ui->verticalLayout->insertWidget(insert_idx, touch_screen_group);
    RetranslateUI();
#endif
    SetConfiguration();
}

ConfigureWeb::~ConfigureWeb() = default;

void ConfigureWeb::SetConfiguration() {

    ui->web_api_url_lineedit->setText(
        QString::fromStdString(Settings::values.web_api_url.GetValue()));
    ui->token_lineedit->setText(QString::fromStdString(Settings::values.network_token.GetValue()));

#ifdef ENABLE_DISCORD_RPC
    ui->toggle_discordrpc->setChecked(UISettings::values.enable_discord_presence.GetValue());
#endif
#ifdef ENABLE_NETWORK_STREAMING
    toggle_touch_screen_streaming->setChecked(
        UISettings::values.enable_touch_screen_streaming.GetValue());
#endif
}

void ConfigureWeb::ApplyConfiguration() {
#ifdef ENABLE_DISCORD_RPC
    UISettings::values.enable_discord_presence = ui->toggle_discordrpc->isChecked();
#endif
#ifdef ENABLE_NETWORK_STREAMING
    UISettings::values.enable_touch_screen_streaming =
        toggle_touch_screen_streaming->isChecked();
#endif

    Settings::values.web_api_url = ui->web_api_url_lineedit->text().toStdString();
    Settings::values.network_token = ui->token_lineedit->text().toStdString();
}

void ConfigureWeb::RetranslateUI() {
    ui->retranslateUi(this);
#ifdef ENABLE_NETWORK_STREAMING
    if (touch_screen_group) {
        touch_screen_group->setTitle(tr("Touch Screen Streaming"));
        toggle_touch_screen_streaming->setText(
            tr("Enable wireless Touch Screen server (LAN / mDNS)"));
        touch_screen_hint->setText(
            tr("Listens on TCP port 27500 (_azahar._tcp.) with zero overhead until an Azahar "
               "Touch Screen device connects."));
    }
#endif
}
