#include <QSet>
#include <QTimer>
#include <QElapsedTimer>
#include <QTimer>
#include <QSaveFile>
#include <QStandardPaths>
#include <QDir>
#include <algorithm>
#include <algorithm>
#include <cstdlib>
#include "obs-legendas-native-source.cpp"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <memory>
#include <cstring>
#include <windows.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QPushButton>
#include <QListWidget>
#include <QComboBox>
#include <QFontComboBox>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QSpinBox>
#include <QLineEdit>
#include <QLabel>
#include <QFileDialog>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <utility>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QMessageBox>
#include <QInputDialog>
#include <QUuid>
#include <QStringList>
#include <QSignalBlocker>
#include <vector>


// OBS_LEGENDAS_GDI_MEASURE_V2: mesma familia, altura e flags do Texto (GDI+).
class ObsGdiMeasure {
    ULONG_PTR token = 0;
    HDC dc = nullptr;
    HFONT handle = nullptr;
    std::unique_ptr<Gdiplus::Font> font;
    std::unique_ptr<Gdiplus::Graphics> graphics;
public:
    ObsGdiMeasure(const QString &family, const QString &style, int height) {
        Gdiplus::GdiplusStartupInput input;
        if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) return;
        dc = CreateCompatibleDC(nullptr);
        if (!dc) return;
        LOGFONTW lf = {};
        lf.lfHeight = height; // OBS usa face_size diretamente em LOGFONT.
        lf.lfWeight = obsLegendasBold(style) ? FW_BOLD : FW_DONTCARE;
        lf.lfItalic = obsLegendasItalic(style);
        lf.lfQuality = ANTIALIASED_QUALITY;
        lf.lfCharSet = DEFAULT_CHARSET;
        const QString face = family.left(LF_FACESIZE - 1);
        memcpy(lf.lfFaceName, face.utf16(), size_t(face.size()) * sizeof(wchar_t));
        handle = CreateFontIndirectW(&lf);
        if (!handle) return;
        font.reset(new Gdiplus::Font(dc, handle));
        graphics.reset(new Gdiplus::Graphics(dc));
    }
    ~ObsGdiMeasure() {
        graphics.reset(); font.reset();
        if (handle) DeleteObject(handle);
        if (dc) DeleteDC(dc);
        if (token) Gdiplus::GdiplusShutdown(token);
    }
    qreal width(const QString &s) const {
        if (!font || !graphics || font->GetLastStatus() != Gdiplus::Ok) return 1e9;
        Gdiplus::StringFormat format;
        format.SetFormatFlags(Gdiplus::StringFormatFlagsNoFitBlackBox |
                              Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
        Gdiplus::RectF box;
        const Gdiplus::Status result = graphics->MeasureString(
            reinterpret_cast<const WCHAR *>(s.utf16()), s.size(), font.get(),
            Gdiplus::PointF(0.0f, 0.0f), &format, &box);
        return result == Gdiplus::Ok ? box.Width : 1e9;
    }
    static bool obsLegendasBold(const QString &s) {
        return s.contains("bold", Qt::CaseInsensitive) ||
               s.contains("negrito", Qt::CaseInsensitive);
    }
    static bool obsLegendasItalic(const QString &s) {
        return s.contains("italic", Qt::CaseInsensitive) ||
               s.contains("italico", Qt::CaseInsensitive) ||
               s.contains("itálico", Qt::CaseInsensitive);
    }
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-legendas", "pt-BR")


// OBS_LEGENDAS_B4_SCENE_TARGET: primeira fonte de legenda visivel na cena ativa.
// OBS_LEGENDAS_B6: procura fonte visivel em cenas aninhadas e grupos.
struct SubtitleSearch { obs_source_t *result=nullptr; QSet<obs_source_t *> visited; int depth=0; };
static bool findSubtitleDeep(obs_scene_t *, obs_sceneitem_t *item, void *opaque) {
    auto *ctx=static_cast<SubtitleSearch *>(opaque);
    if(ctx->result || !obs_sceneitem_visible(item)) return !ctx->result;
    obs_source_t *candidate=obs_sceneitem_get_source(item);
    if(!candidate) return true;
    const char *id=obs_source_get_unversioned_id(candidate);
    if(id && (QByteArray(id)=="obs_legendas_video" || QByteArray(id)=="text_gdiplus")) {
        ctx->result=obs_source_get_ref(candidate);
        return false;
    }
    if(ctx->depth>=12 || ctx->visited.contains(candidate)) return true;
    ctx->visited.insert(candidate);
    ++ctx->depth;
    if(obs_scene_t *nested=obs_scene_from_source(candidate))
        obs_scene_enum_items(nested, findSubtitleDeep, ctx);
    else if(obs_sceneitem_is_group(item))
        obs_sceneitem_group_enum_items(item, findSubtitleDeep, ctx);
    --ctx->depth;
    return !ctx->result;
}
static obs_source_t *currentSubtitleSource() {
    obs_source_t *root=obs_frontend_get_current_scene();
    if(!root) return nullptr;
    SubtitleSearch ctx;
    ctx.visited.insert(root);
    if(obs_scene_t *scene=obs_scene_from_source(root))
        obs_scene_enum_items(scene, findSubtitleDeep, &ctx);
    obs_source_release(root);
    return ctx.result;
}

struct TextFile { QString name, text, path; };
struct SubtitleScene { QString name; std::vector<TextFile> files; };

class LegendasDock : public QWidget {
    QComboBox *scenes, *files, *styles;
    QFontComboBox *fonts;
    QSpinBox *size, *width, *lines;
    QComboBox *transitionMode=nullptr;
    QSpinBox *transitionMs=nullptr;
    QLineEdit *target;
    QListWidget *slides;
    QLabel *status, *activeFileLabel = nullptr;
    std::vector<SubtitleScene> collection{{"Cena 1", {}}};
    QStringList pages;
    int onAir = -1;
    int sceneIndex() const { return scenes->currentIndex(); }
    SubtitleScene &scene() { return collection.at(size_t(sceneIndex())); }
    void refreshScenes() {
        QSignalBlocker block(scenes); scenes->clear();
        for (const auto &s : collection) scenes->addItem(s.name);
        scenes->setCurrentIndex(0); refreshFiles();
    }
    void refreshFiles() {
        QSignalBlocker block(files); files->clear();
        if (sceneIndex() < 0) return;
        for (const auto &f : scene().files) files->addItem(f.name);
        if (activeFileLabel) activeFileLabel->setText(files->currentIndex() >= 0 ? files->currentText() : "Nenhum TXT carregado");
        rebuild();
    }
    QFont chosenFont() const {
        QFont f(fonts->currentFont()); f.setPixelSize(size->value());
        f.setStyleName(styles->currentText()); return f;
    }
    void refreshStyles() {
        const QString family = fonts->currentFont().family();
        const QStringList names = QFontDatabase::styles(family);
        QSignalBlocker block(styles); styles->clear(); styles->addItems(names);
        if (styles->count()) styles->setCurrentIndex(0);
        rebuild();
    }
    void rebuild() {
        // OBS_LEGENDAS_COMANDOS_TXT_V1
        // Comandos em linhas isoladas: [NOVO SLIDE] e [QUEBRA DE LINHA].
        pages.clear(); slides->clear(); onAir = -1;
        if (sceneIndex() < 0 || files->currentIndex() < 0) return;
        QString text = scene().files.at(size_t(files->currentIndex())).text;
        text.replace("\r", "");

        const ObsGdiMeasure gdiMetrics(fonts->currentFont().family(),
                                       styles->currentText(), size->value());
        obs_source_t *active = currentSubtitleSource();
        const char *id = active ? obs_source_get_unversioned_id(active) : nullptr;
        const bool native = id && QByteArray(id) == "obs_legendas_video";
        int available = width->value();
        if (native) {
            obs_data_t *settings = obs_source_get_settings(active);
            const int box = int(obs_data_get_int(settings, "box_width"));
            const int outline = int(obs_data_get_int(settings, "outline_size"));
            const int sx = int(obs_data_get_int(settings, "shadow_x"));
            const int sy = int(obs_data_get_int(settings, "shadow_y"));
            const int pad = std::max(8, outline + std::max(std::abs(sx), std::abs(sy)) + 4);
            if (box > 0) available = std::min(available, std::max(1, box - 2 * pad));
            obs_data_release(settings);
        }
        if (active) obs_source_release(active);
        const QFontMetricsF qtMetrics(chosenFont());
        auto textWidth = [&](const QString &value) -> qreal {
            return native ? qtMetrics.horizontalAdvance(value) : gdiMetrics.width(value);
        };

        QStringList group;
        QString line;
        auto emitSlide = [&]() {
            if (!group.isEmpty()) {
                pages << group.join("\n");
                group.clear();
            }
        };
        auto emitLine = [&]() {
            if (line.isEmpty()) return;
            group << line;
            line.clear();
            if (group.size() >= lines->value()) emitSlide();
        };
        // OBS_LEGENDAS_B5: comandos reconhecidos em qualquer posicao.
        const QRegularExpression commands("<(NOVO SLIDE|QUEBRA DE LINHA)>",
                                          QRegularExpression::CaseInsensitiveOption);
        int offset = 0;
        auto appendWords = [&](const QString &chunk) {
            const QStringList words = chunk.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
            for (const QString &word : words) {
                const QString candidate = line.isEmpty() ? word : line + " " + word;
                if (!line.isEmpty() && textWidth(candidate) > available) emitLine();
                line = line.isEmpty() ? word : line + " " + word;
            }
        };
        QRegularExpressionMatchIterator matches = commands.globalMatch(text);
        while (matches.hasNext()) {
            const QRegularExpressionMatch match = matches.next();
            appendWords(text.mid(offset, match.capturedStart() - offset));
            emitLine();
            if (match.captured(1).compare("NOVO SLIDE", Qt::CaseInsensitive) == 0)
                emitSlide();
            offset = match.capturedEnd();
        }
        appendWords(text.mid(offset));
        emitLine();
        emitSlide();
        for (int i = 0; i < pages.size(); ++i)
            slides->addItem(QString::number(i + 1) + "  " + pages.at(i));
    }
    void writeText(const QString &text) {
        obs_source_t *source = currentSubtitleSource();
        if (!source) { status->setText("Nenhuma fonte de legenda visivel na cena ativa"); return; }
        const char *id = obs_source_get_unversioned_id(source);
        const bool native = id && QByteArray(id) == "obs_legendas_video";
        if (!native && (!id || QByteArray(id) != "text_gdiplus")) {
            status->setText("Escolha Texto (GDI+) ou OBS Legendas (Nativo)");
            obs_source_release(source); return;
        }
        if (native) {
            obs_data_t *settings = obs_source_get_settings(source);
            obs_data_set_string(settings, "text", text.toUtf8().constData());
            obs_data_set_string(settings, "family", fonts->currentFont().family().toUtf8().constData());
            obs_data_set_string(settings, "style", styles->currentText().toUtf8().constData());
            obs_data_set_int(settings, "font_size", size->value());
            obs_data_set_string(settings, "transition_mode", transitionMode->currentData().toString().toUtf8().constData());
            obs_data_set_int(settings, "transition_ms", transitionMs->value());
            obs_source_update(source, settings);
            obs_data_release(settings);
            obs_source_release(source);
            status->setText(text.isEmpty() ? "Oculta" : "Legenda nativa exibida");
            return;
        }
        // PARTE_A_FONTE_EXATA: tamanho fixo em pt; texto quebra por largura.
        // Preserve as demais propriedades da fonte (cores, contorno, alinhamento).
        obs_data_t *settings = obs_source_get_settings(source);
        obs_data_t *fontSettings = obs_data_get_obj(settings, "font");
        if (!fontSettings) fontSettings = obs_data_create();
        const QByteArray family = fonts->currentFont().family().toUtf8();
        const QByteArray style = styles->currentText().toUtf8();
        obs_data_set_string(fontSettings, "face", family.constData());
        obs_data_set_string(fontSettings, "style", style.constData());
        obs_data_set_int(fontSettings, "size", size->value());
        const QString styleName = styles->currentText();
        const int fontFlags = (ObsGdiMeasure::obsLegendasBold(styleName) ? OBS_FONT_BOLD : 0) |
                              (ObsGdiMeasure::obsLegendasItalic(styleName) ? OBS_FONT_ITALIC : 0);
        obs_data_set_int(fontSettings, "flags", fontFlags);
        obs_data_set_obj(settings, "font", fontSettings);
        obs_data_set_bool(settings, "read_from_file", false);
        obs_data_set_string(settings, "text", text.toUtf8().constData());
        obs_source_update(source, settings);
        obs_data_release(fontSettings);
        obs_data_release(settings);
        obs_source_release(source);
        status->setText(text.isEmpty() ? "Oculta" : "Texto enviado diretamente ao OBS");
    }
    void showSlide(int index) {
        if (index < 0 || index >= pages.size()) return;
        onAir = index; writeText(pages.at(index)); slides->setCurrentRow(index);
    }
    void hide() { onAir = -1; writeText(""); }
    void importTxt() {
        const auto paths = QFileDialog::getOpenFileNames(this, "Importar TXT", {}, "Texto (*.txt)");
        for (const auto &path : paths) {
            QFile f(path);
            if (f.open(QIODevice::ReadOnly)) scene().files.push_back({QFileInfo(f).fileName(), QString::fromUtf8(f.readAll()), path});
        }
        hide(); refreshFiles();
    }
    void exportCollection() {
        QString path = QFileDialog::getSaveFileName(this, "Exportar coleção", "colecao-legendas.json", "JSON (*.json)");
        if (path.isEmpty()) return;
        QJsonArray array;
        for (const auto &s : collection) {
            QJsonArray entries;
            for (const auto &f : s.files) entries.append(QJsonObject{{"name", f.name}, {"text", f.text}, {"path", f.path}});
            array.append(QJsonObject{{"name", s.name}, {"files", entries}});
        }
        QJsonObject root{{"scenes", array}, {"width", width->value()}, {"lines", lines->value()},
                         {"size", size->value()}, {"family", fonts->currentFont().family()},
                         {"style", styles->currentText()}, {"target", target->text()}};
        QFile f(path); if (f.open(QIODevice::WriteOnly)) f.write(QJsonDocument(root).toJson());
    }
    void importCollection() {
        QString path = QFileDialog::getOpenFileName(this, "Importar coleção", {}, "JSON (*.json)");
        QFile f(path); if (path.isEmpty() || !f.open(QIODevice::ReadOnly)) return;
        const auto root = QJsonDocument::fromJson(f.readAll()).object();
        std::vector<SubtitleScene> incoming;
        for (const auto &value : root.value("scenes").toArray()) {
            auto obj = value.toObject(); SubtitleScene s{obj.value("name").toString(), {}};
            for (const auto &item : obj.value("files").toArray()) {
                auto o = item.toObject(); s.files.push_back({o.value("name").toString(), o.value("text").toString(), o.value("path").toString()});
            }
            incoming.push_back(std::move(s));
        }
        if (incoming.empty()) { QMessageBox::warning(this, "Erro", "Coleção sem cenas."); return; }
        hide(); collection = std::move(incoming);
        width->setValue(root.value("width").toInt(1200)); lines->setValue(root.value("lines").toInt(2));
        size->setValue(root.value("size").toInt(48));
        fonts->setCurrentFont(QFont(root.value("family").toString("Arial")));
        styles->setCurrentText(root.value("style").toString());
        target->setText(root.value("target").toString()); refreshScenes();
    }

    QString persistencePath() const {
        const QString folder=QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        QDir().mkpath(folder);
        return folder + "/obs-legendas-colecao.json";
    }
    void saveAutomatic() const {
        QJsonArray array;
        for (const auto &sc : collection) {
            QJsonArray entries;
            for (const auto &f : sc.files)
                entries.append(QJsonObject{{"name",f.name},{"text",f.text},{"path",f.path}});
            array.append(QJsonObject{{"name",sc.name},{"files",entries}});
        }
        QJsonObject root{{"scenes",array},{"selectedScene",sceneIndex()},
            {"selectedFile",files->currentIndex()},
            {"width",width->value()},{"lines",lines->value()},{"size",size->value()},
            {"family",fonts->currentFont().family()},{"style",styles->currentText()}};
        QSaveFile f(persistencePath());
        if(f.open(QIODevice::WriteOnly)) { f.write(QJsonDocument(root).toJson()); f.commit(); }
    }
    void loadAutomatic() {
        QFile f(persistencePath()); if(!f.open(QIODevice::ReadOnly)) return;
        QJsonParseError error;
        const QJsonDocument doc=QJsonDocument::fromJson(f.readAll(),&error);
        if(error.error!=QJsonParseError::NoError || !doc.isObject()) return;
        const QJsonObject root=doc.object();
        std::vector<SubtitleScene> incoming;
        for(const auto &v:root.value("scenes").toArray()) {
            const auto obj=v.toObject(); SubtitleScene sc{obj.value("name").toString(),{}};
            for(const auto &item:obj.value("files").toArray()) {
                const auto o=item.toObject();
                sc.files.push_back({o.value("name").toString(),o.value("text").toString(),o.value("path").toString()});
            }
            incoming.push_back(std::move(sc));
        }
        if(incoming.empty()) return;
        collection=std::move(incoming);
        width->setValue(root.value("width").toInt(1200));
        lines->setValue(root.value("lines").toInt(2));
        size->setValue(root.value("size").toInt(48));
        fonts->setCurrentFont(QFont(root.value("family").toString("Arial")));
        refreshScenes();
        scenes->setCurrentIndex(std::clamp(root.value("selectedScene").toInt(),0,int(collection.size())-1));
        refreshFiles();
        if(files->count()) files->setCurrentIndex(std::clamp(root.value("selectedFile").toInt(),0,files->count()-1));
        if(activeFileLabel) activeFileLabel->setText(files->currentIndex()>=0 ? files->currentText() : "Nenhum TXT carregado");
        styles->setCurrentText(root.value("style").toString());
        rebuild();
    }

public:
    ~LegendasDock() override { saveAutomatic(); }
    LegendasDock() {
        auto *layout = new QVBoxLayout(this);
        target = new QLineEdit("automatico"); // destino automatico: cena ativa
        scenes = new QComboBox; files = new QComboBox;
        auto *addScene = new QPushButton("+ Cena"), *addFile = new QPushButton("+ TXT");
        auto *renameScene = new QPushButton("Renomear"), *deleteScene = new QPushButton("Excluir");
        auto *sceneRow = new QHBoxLayout;
        sceneRow->addWidget(scenes); sceneRow->addWidget(addScene);
        sceneRow->addWidget(renameScene); sceneRow->addWidget(deleteScene);
        layout->addLayout(sceneRow);
        auto *fileRow = new QHBoxLayout;
        activeFileLabel = new QLabel("Nenhum TXT carregado");
        files->hide();
        fileRow->addWidget(activeFileLabel); fileRow->addWidget(addFile);
        auto *reloadFile = new QPushButton("Atualizar TXT"); fileRow->addWidget(reloadFile);
        layout->addLayout(fileRow);
        lines = new QSpinBox; lines->setRange(1,20); lines->setValue(2);
        width = new QSpinBox; width->setRange(50,10000); width->setValue(1200);
        size = new QSpinBox; size->setRange(6,500); size->setValue(48);
        fonts = new QFontComboBox; styles = new QComboBox;
        auto *settings = new QHBoxLayout;
        for (auto pair : {std::pair<QString,QSpinBox*>{"Linhas",lines}, {"Largura px",width}, {"Tamanho fixo (px)",size}}) {
            auto *column = new QVBoxLayout; column->addWidget(new QLabel(pair.first)); column->addWidget(pair.second); settings->addLayout(column);
        }
        layout->addLayout(settings); layout->addWidget(fonts); layout->addWidget(styles);
        auto *transitionRow=new QHBoxLayout;
        transitionMode=new QComboBox;
        transitionMode->addItem("Cortar", "cut");
        transitionMode->addItem("Fade", "fade");
        transitionMs=new QSpinBox;
        transitionMs->setRange(100,5000);
        transitionMs->setSuffix(" ms");
        transitionMs->setValue(500);
        transitionRow->addWidget(new QLabel("Transição:"));
        transitionRow->addWidget(transitionMode);
        transitionRow->addWidget(new QLabel("Duração:"));
        transitionRow->addWidget(transitionMs);
        layout->addLayout(transitionRow);
        slides = new QListWidget; layout->addWidget(slides);
        auto *buttons = new QHBoxLayout;
        auto *prev = new QPushButton("◀"), *off = new QPushButton("Ocultar"), *next = new QPushButton("▶");
        buttons->addWidget(prev); buttons->addWidget(off); buttons->addWidget(next); layout->addLayout(buttons);
        auto *backup = new QHBoxLayout; auto *exp = new QPushButton("Exportar"), *imp = new QPushButton("Importar");
        backup->addWidget(exp); backup->addWidget(imp); layout->addLayout(backup);
        status = new QLabel("Sem legenda"); layout->addWidget(status);
        connect(addScene,&QPushButton::clicked,this,[this]{
            bool ok=false; auto name=QInputDialog::getText(this,"Nova cena","Nome:",QLineEdit::Normal,{},&ok);
            if(ok && !name.trimmed().isEmpty()){hide();collection.push_back({name,{}}); refreshScenes(); scenes->setCurrentIndex(int(collection.size()-1));}
        });
        connect(renameScene,&QPushButton::clicked,this,[this]{
            const int index = sceneIndex(); if(index < 0) return;
            bool ok=false;
            const QString name=QInputDialog::getText(this,"Renomear cena","Novo nome:",
                QLineEdit::Normal,collection.at(size_t(index)).name,&ok).trimmed();
            if(ok && !name.isEmpty()) {
                collection.at(size_t(index)).name=name;
                scenes->setItemText(index,name);
            }
        });
        connect(deleteScene,&QPushButton::clicked,this,[this]{
            const int index=sceneIndex(); if(index<0) return;
            if(collection.size()<=1) {
                QMessageBox::information(this,"Cenas","Mantenha pelo menos uma cena de legendas."); return;
            }
            if(QMessageBox::question(this,"Excluir cena",
               "Excluir esta cena de legendas e seus arquivos?")!=QMessageBox::Yes) return;
            hide();
            collection.erase(collection.begin()+index);
            refreshScenes();
            scenes->setCurrentIndex(std::min(index,int(collection.size())-1));
        });
        connect(addFile,&QPushButton::clicked,this,[this]{if(sceneIndex()>=0) importTxt();});
        connect(scenes,QOverload<int>::of(&QComboBox::currentIndexChanged),this,[this](int){hide();refreshFiles();});
        connect(files,QOverload<int>::of(&QComboBox::currentIndexChanged),this,[this](int){
            hide(); if(activeFileLabel) activeFileLabel->setText(files->currentIndex()>=0 ? files->currentText() : "Nenhum TXT carregado"); rebuild();
        });
        connect(reloadFile,&QPushButton::clicked,this,[this]{
            if(sceneIndex()<0 || files->currentIndex()<0) return;
            auto &entry=scene().files.at(size_t(files->currentIndex()));
            if(entry.path.isEmpty()) { QMessageBox::warning(this,"Atualizar TXT","Arquivo antigo sem caminho salvo. Importe-o novamente."); return; }
            QFile file(entry.path);
            if(!file.open(QIODevice::ReadOnly)) { QMessageBox::warning(this,"Atualizar TXT","Nao foi possivel abrir: "+entry.path); return; }
            hide(); entry.text=QString::fromUtf8(file.readAll()); rebuild();
            status->setText("TXT atualizado: "+entry.name);
        });
        for(auto *spin : {lines,width,size}) connect(spin,QOverload<int>::of(&QSpinBox::valueChanged),this,[this](int){hide();rebuild();});
        connect(fonts,&QFontComboBox::currentFontChanged,this,[this](const QFont&){hide();refreshStyles();});
        connect(styles,&QComboBox::currentTextChanged,this,[this](const QString&){hide();rebuild();});
        connect(slides,&QListWidget::itemClicked,this,[this](QListWidgetItem *item){showSlide(slides->row(item));});
        connect(prev,&QPushButton::clicked,this,[this]{showSlide(onAir<0?0:onAir-1);});
        connect(next,&QPushButton::clicked,this,[this]{showSlide(onAir<0?0:onAir+1);});
        connect(off,&QPushButton::clicked,this,[this]{hide();});
        connect(exp,&QPushButton::clicked,this,[this]{exportCollection();});
        connect(imp,&QPushButton::clicked,this,[this]{importCollection();});
        refreshScenes(); refreshStyles();
        loadAutomatic();
        auto *autosave=new QTimer(this);
        connect(autosave,&QTimer::timeout,this,[this]{saveAutomatic();});
        autosave->start(3000);
    }
};

bool obs_module_load(void) {
    registerObsLegendasNativeSource();
    auto *dock = new LegendasDock();
    if (!obs_frontend_add_dock_by_id("obs_legendas_native", "OBS Legendas", dock)) {
        delete dock; return false;
    }
    blog(LOG_INFO,"OBS Legendas native dock loaded");
    return true;
}
