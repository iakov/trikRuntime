/****************************************************************************
** Generated QML type registration code
**
** WARNING! All changes made in this file will be lost!
*****************************************************************************/

#include <QtQml/qqml.h>
#include <QtQml/qqmlmoduleregistration.h>

#include <mainMenuManager.h>
#include <testingManager.h>
#include <wiFiMode.h>

void qml_register_types_com_trikGui()
{
    qmlRegisterTypesAndRevisions<trikGui::MainMenuManager>("com.trikGui", 1);
    qmlRegisterTypesAndRevisions<trikGui::TestingManager>("com.trikGui", 1);
    qmlRegisterTypesAndRevisions<trikGui::WiFiMode>("com.trikGui", 1);
    qmlRegisterModule("com.trikGui", 1, 0);
}

static const QQmlModuleRegistration registration("com.trikGui", 1, qml_register_types_com_trikGui);
