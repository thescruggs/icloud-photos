// SPDX-License-Identifier: GPL-3.0-or-later
// QML registrations of the app's C++ types (they live in nimbusapp_core,
// which has no QML module of its own).
#pragma once

#include "accountcontroller.h"
#include "albumsmodel.h"
#include "appcontroller.h"
#include "appsettings.h"
#include "downloadmanager.h"
#include "uploadqueue.h"
#include "viewercontroller.h"
#include "writecontroller.h"
#include "gridrowsmodel.h"
#include "photomodel.h"
#include "syncstatus.h"

#include <QJSEngine>
#include <QQmlEngine>

/// The App singleton: the one AppController, created in main().
struct AppForeign {
    Q_GADGET
    QML_FOREIGN(AppController)
    QML_NAMED_ELEMENT(App)
    QML_SINGLETON
public:
    inline static AppController *instance = nullptr;
    static AppController *create(QQmlEngine *, QJSEngine *engine)
    {
        Q_ASSERT(instance);
        Q_ASSERT(engine->thread() == instance->thread());
        QJSEngine::setObjectOwnership(instance, QJSEngine::CppOwnership);
        return instance;
    }
};

struct AccountControllerForeign {
    Q_GADGET
    QML_FOREIGN(AccountController)
    QML_NAMED_ELEMENT(AccountController)
    QML_UNCREATABLE("Use App.account")
};

struct PhotoModelForeign {
    Q_GADGET
    QML_FOREIGN(PhotoModel)
    QML_NAMED_ELEMENT(PhotoModel)
    QML_UNCREATABLE("Use App.photos")
};

struct GridRowsModelForeign {
    Q_GADGET
    QML_FOREIGN(GridRowsModel)
    QML_NAMED_ELEMENT(GridRowsModel)
    QML_UNCREATABLE("Use App.rows")
};

struct AlbumsModelForeign {
    Q_GADGET
    QML_FOREIGN(AlbumsModel)
    QML_NAMED_ELEMENT(AlbumsModel)
    QML_UNCREATABLE("Use App.albums")
};

struct SyncStatusForeign {
    Q_GADGET
    QML_FOREIGN(SyncStatus)
    QML_NAMED_ELEMENT(SyncStatus)
    QML_UNCREATABLE("Use App.sync")
};

struct AppSettingsForeign {
    Q_GADGET
    QML_FOREIGN(AppSettings)
    QML_NAMED_ELEMENT(AppSettings)
    QML_UNCREATABLE("Use App.settings")
};

struct DownloadManagerForeign {
    Q_GADGET
    QML_FOREIGN(DownloadManager)
    QML_NAMED_ELEMENT(DownloadManager)
    QML_UNCREATABLE("Use App.downloads")
};

struct ViewerControllerForeign {
    Q_GADGET
    QML_FOREIGN(ViewerController)
    QML_NAMED_ELEMENT(ViewerController)
    QML_UNCREATABLE("Use App.viewer")
};

struct WriteControllerForeign {
    Q_GADGET
    QML_FOREIGN(WriteController)
    QML_NAMED_ELEMENT(WriteController)
    QML_UNCREATABLE("Use App.writes")
};

struct UploadQueueForeign {
    Q_GADGET
    QML_FOREIGN(UploadQueue)
    QML_NAMED_ELEMENT(UploadQueue)
    QML_UNCREATABLE("Use App.writes.uploads")
};
