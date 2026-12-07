#include "licensesdialog.h"

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFontDatabase>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSplitter>
#include <QTextCodec>
#include <QVBoxLayout>

namespace {

struct LicenseEntry
{
    const char *title;    // list entry
    const char *resource; // :/licenses/...
};

// Same set as the installer's licenses\ folder (build.ps1, installer/THIRD_PARTY.txt).
const LicenseEntry kLicenses[] = {
    {"Overview (third-party components)", ":/licenses/THIRD_PARTY.txt"},
    {"iSCSI Target Server — GNU GPL v3", ":/licenses/iSCSITarget-LICENSE.txt"},
    {"Qt 5.14.2 — GNU LGPL v3 / GPL v3", ":/licenses/Qt-LICENSE.txt"},
    {"GCC runtime — Runtime Library Exception", ":/licenses/gcc-COPYING.RUNTIME.txt"},
    {"GCC runtime — GNU GPL v3", ":/licenses/gcc-COPYING3.txt"},
    {"winpthreads — MIT / ZPL 2.1", ":/licenses/winpthreads-COPYING.txt"},
    {"MinGW-w64 runtime", ":/licenses/mingw-w64-runtime-COPYING.txt"},
};
constexpr int kLicenseCount = int(sizeof kLicenses / sizeof kLicenses[0]);

QString readResource(const char *path)
{
    QFile f(QString::fromLatin1(path));
    if (!f.open(QIODevice::ReadOnly))
        return QStringLiteral("(license text not found: %1)").arg(QString::fromLatin1(path));
    // UTF-8, or Windows-1252 for older texts (Qt's LICENSE has a cp1252 apostrophe)
    const QByteArray data = f.readAll();
    QTextCodec::ConverterState state;
    const QString utf8 = QTextCodec::codecForName("UTF-8")->toUnicode(data.constData(), data.size(), &state);
    if (state.invalidChars == 0)
        return utf8;
    if (QTextCodec *cp = QTextCodec::codecForName("Windows-1252"))
        return cp->toUnicode(data);
    return QString::fromLatin1(data);
}

} // namespace

void showLicensesDialog(QWidget *parent)
{
    QDialog dlg(parent);
    dlg.setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    dlg.setWindowTitle(QObject::tr("Licenses"));
    auto *lay = new QVBoxLayout(&dlg);
    auto *intro = new QLabel(QObject::tr(
        "PANDATA iSCSI Target Server © 2026 Pandata Sp. z o.o. is free software under the "
        "GNU GPL v3. It uses the following third-party software. Select a component to read "
        "its license."));
    intro->setWordWrap(true);
    lay->addWidget(intro);

    auto *list = new QListWidget;
    for (const LicenseEntry &e : kLicenses)
        list->addItem(QString::fromUtf8(e.title));
    auto *view = new QPlainTextEdit;
    view->setReadOnly(true);
    view->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    QObject::connect(list, &QListWidget::currentRowChanged, view, [view](int row) {
        if (row >= 0 && row < kLicenseCount)
            view->setPlainText(readResource(kLicenses[row].resource));
    });
    auto *split = new QSplitter(Qt::Horizontal);
    split->addWidget(list);
    split->addWidget(view);
    split->setStretchFactor(1, 1);
    split->setSizes({300, 600});
    lay->addWidget(split, 1);

    auto *bb = new QDialogButtonBox(QDialogButtonBox::Close);
    QPushButton *qt = bb->addButton(QObject::tr("About Qt"), QDialogButtonBox::ActionRole);
    QObject::connect(qt, &QPushButton::clicked, &dlg, [] { QApplication::aboutQt(); });
    QObject::connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    lay->addWidget(bb);
    list->setCurrentRow(0);
    dlg.resize(960, 620);
    dlg.exec();
}
