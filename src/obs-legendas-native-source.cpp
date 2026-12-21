#include <QTimer>
#include <QElapsedTimer>
#include <QObject>
#include <QRegularExpression>
// Experimental native video source for OBS Legendas, v0.1
#include <obs-module.h>
#include <util/platform.h>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QFontMetricsF>
#include <QColor>
#include <QStringList>
#include <algorithm>
#include <cmath>

namespace {
struct NativeText {
    obs_source_t *source = nullptr;
    QTimer *animTimer = nullptr;
    QElapsedTimer animClock;
    QString fromText;
    QString toText;
    QString transitionMode = "cut";
    int transitionMs = 500;
    int animationMs = 500;
    bool animating = false;
    bool entering = false;
    bool leaving = false;
    QString text;
    QString family = "Montserrat";
    QString style = "SemiBold";
    int fontSize = 90;
    int boxW = 1920, boxH = 360;
    QString horizontal = "center", vertical = "center";
    int outlineSize = 6;
    int shadowX = 3, shadowY = 3;
    QColor fill = Qt::white;
    QColor outline = Qt::black;
    QColor shadow = QColor(0, 0, 0, 170);
};

static QColor obsColor(obs_data_t *settings, const char *name, int defaultValue) {
    const uint32_t rgb = static_cast<uint32_t>(obs_data_get_int(settings, name));
    const uint32_t val = rgb ? rgb : static_cast<uint32_t>(defaultValue);
    return QColor::fromRgb(static_cast<int>(val & 0xff),
                           static_cast<int>((val >> 8) & 0xff),
                           static_cast<int>((val >> 16) & 0xff));
}

static void publish(NativeText *s) {
    if (!s || !s->source) return;
    QImage image(s->boxW, s->boxH, QImage::Format_ARGB32);
    image.fill(Qt::transparent);
    // OBS_LEGENDAS_B7_FADE: atualiza o slide antes de desenhar o quadro.
    if (s->animating && !s->entering && !s->leaving &&
        s->animClock.elapsed() * 2 >= s->animationMs)
        s->text = s->toText;
    if (!s->text.isEmpty()) {
        QPainter painter(&image);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::TextAntialiasing, true);
        QFont font(s->family);
        font.setPixelSize(s->fontSize);
        if (s->style.contains("semibold", Qt::CaseInsensitive) ||
            s->style.contains("demibold", Qt::CaseInsensitive)) font.setWeight(QFont::DemiBold);
        else if (s->style.contains("bold", Qt::CaseInsensitive)) font.setWeight(QFont::Bold);
        font.setItalic(s->style.contains("italic", Qt::CaseInsensitive));
        QFontMetricsF fm(font);
        // Margin accommodates external outline and shadow, including negative offsets.
        const qreal padding = std::max(8.0, double(s->outlineSize +
            std::max(std::abs(s->shadowX), std::abs(s->shadowY)) + 4));
        const qreal usableW = std::max(1.0, s->boxW - 2.0 * padding);
        const qreal usableH = std::max(1.0, s->boxH - 2.0 * padding);
        // OBS_LEGENDAS_B4: O painel e o unico responsavel pela quebra.
        // Respeitar exatamente as linhas recebidas, sem reformatar aqui.
        const QStringList lines = s->text.split('\n');
        bool oversizedWord = false;
        for (const QString &line : lines)
            if (fm.horizontalAdvance(line) > usableW) oversizedWord = true;
        const qreal step = fm.lineSpacing() * 1.08;
        const qreal totalH = lines.isEmpty() ? 0 : (lines.size() - 1) * step + fm.height();
        if (oversizedWord || totalH > usableH) {
            blog(LOG_WARNING, "OBS Legendas: slide excede a caixa; ajuste largura/altura ou quantidade de palavras. Nenhuma quebra extra sera aplicada.");
        }
        const qreal top = s->vertical == "top" ? padding :
            s->vertical == "bottom" ? s->boxH - padding - totalH :
            (s->boxH - totalH) / 2.0;
        // Never draw outside the box, even when the chosen font cannot fit.
        painter.setClipRect(QRectF(padding, padding, usableW, usableH));
        for (int i = 0; i < lines.size(); ++i) {
            const QString &line = lines.at(i);
            const qreal advance = fm.horizontalAdvance(line);
            const qreal x = s->horizontal == "left" ? padding :
                s->horizontal == "right" ? s->boxW - padding - advance :
                (s->boxW - advance) / 2.0;
            QPainterPath glyphs;
            glyphs.addText(x, top + fm.ascent() + i * step, font, line);
            if (s->shadow.alpha() > 0) {
                painter.save();
                painter.translate(s->shadowX, s->shadowY);
                painter.fillPath(glyphs, s->shadow);
                painter.restore();
            }
            if (s->outlineSize > 0) {
                QPen stroke(s->outline, s->outlineSize * 2.0,
                            Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
                painter.strokePath(glyphs, stroke);
            }
            painter.fillPath(glyphs, s->fill);
        }
        painter.end();
    }
    if (s->animating) {
        const qreal p = std::clamp(qreal(s->animClock.elapsed()) / std::max(1, s->animationMs), 0.0, 1.0);
        // First half fades out; second half fades the new text in.
        const qreal opacity = s->leaving ? 1.0-p : s->entering ? p :
                              (p < 0.5 ? 1.0-2.0*p : (p-0.5)*2.0);
        const int alpha = int(std::clamp(opacity, 0.0, 1.0)*255);
        for (int y=0; y<image.height(); ++y) {
            QRgb *row=reinterpret_cast<QRgb *>(image.scanLine(y));
            for (int x=0; x<image.width(); ++x) {
                const QRgb c=row[x];
                row[x]=qRgba(qRed(c),qGreen(c),qBlue(c),qAlpha(c)*alpha/255);
            }
        }
        if (p>=1.0) {
            s->animating=false;
            if (s->leaving) s->text.clear();
            else s->text=s->toText;
            s->entering=s->leaving=false;
            if(s->animTimer) s->animTimer->stop();
        }
    }
    obs_source_frame frame = {};
    frame.format = VIDEO_FORMAT_BGRA;
    frame.width = s->boxW;
    frame.height = s->boxH;
    frame.data[0] = const_cast<uint8_t *>(image.constBits());
    frame.linesize[0] = static_cast<uint32_t>(image.bytesPerLine());
    frame.timestamp = os_gettime_ns();
    frame.full_range = true;
    obs_source_output_video(s->source, &frame);
}

static const char *nativeName(void *) { return "OBS Legendas (Nativo)"; }
static void nativeUpdate(void *data, obs_data_t *settings) {
    auto *s = static_cast<NativeText *>(data);
    const QString incoming = QString::fromUtf8(obs_data_get_string(settings, "text"));
    const QString previous = s->text;
    const QString mode = QString::fromUtf8(obs_data_get_string(settings, "transition_mode"));
    const int chosenMs = std::clamp(int(obs_data_get_int(settings, "transition_ms")), 100, 5000);
    s->transitionMode = mode.isEmpty() ? "cut" : mode;
    s->transitionMs = chosenMs;
    if (previous != incoming) {
        s->fromText = previous; s->toText = incoming;
        s->entering = previous.isEmpty() && !incoming.isEmpty();
        s->leaving = !previous.isEmpty() && incoming.isEmpty();
        s->animationMs = s->transitionMode == "fade" ? chosenMs : 500;
        s->animating = s->entering || s->leaving || s->transitionMode == "fade";
        s->animClock.start();
        if (!s->animating || s->entering) s->text = incoming;
        /* B7: animacao dirigida por video_tick */
    }
    s->family = QString::fromUtf8(obs_data_get_string(settings, "family"));
    s->style = QString::fromUtf8(obs_data_get_string(settings, "style"));
    s->fontSize = std::clamp(static_cast<int>(obs_data_get_int(settings, "font_size")), 6, 250);
    s->boxW = std::clamp(static_cast<int>(obs_data_get_int(settings, "box_width")), 200, 4096);
    s->boxH = std::clamp(static_cast<int>(obs_data_get_int(settings, "box_height")), 80, 2160);
    s->horizontal = QString::fromUtf8(obs_data_get_string(settings, "align_horizontal"));
    s->vertical = QString::fromUtf8(obs_data_get_string(settings, "align_vertical"));
    s->outlineSize = std::clamp(static_cast<int>(obs_data_get_int(settings, "outline_size")), 0, 40);
    s->shadowX = std::clamp(static_cast<int>(obs_data_get_int(settings, "shadow_x")), -50, 50);
    s->shadowY = std::clamp(static_cast<int>(obs_data_get_int(settings, "shadow_y")), -50, 50);
    s->fill = obsColor(settings, "fill_color", 0xffffff);
    s->outline = obsColor(settings, "outline_color", 0);
    s->shadow = QColor(0, 0, 0, std::clamp(static_cast<int>(obs_data_get_int(settings, "shadow_opacity")), 0, 100) * 255 / 100);
    publish(s);
}
static void *nativeCreate(obs_data_t *settings, obs_source_t *source) {
    auto *s = new NativeText;
    nativeUpdate(s, settings); // configure sem publicar durante create
    s->source = source;
    s->animTimer = new QTimer();
    s->animTimer->setInterval(16);
    QObject::connect(s->animTimer, &QTimer::timeout, [s]{publish(s);});
    /* B7: animacao dirigida por video_tick */
    return s;
}
static void nativeDestroy(void *data) {
    auto *s=static_cast<NativeText *>(data);
    if(s->animTimer) {s->animTimer->stop(); delete s->animTimer;}
    delete s;
}
static void nativeDefaults(obs_data_t *s) {
    obs_data_set_default_string(s, "family", "Montserrat");
    obs_data_set_default_string(s, "style", "SemiBold");
    obs_data_set_default_string(s, "transition_mode", "cut");
    obs_data_set_default_int(s, "transition_ms", 500);
    obs_data_set_default_int(s, "font_size", 90);
    obs_data_set_default_int(s, "box_width", 1920);
    obs_data_set_default_int(s, "box_height", 360);
    obs_data_set_default_string(s, "align_horizontal", "center");
    obs_data_set_default_string(s, "align_vertical", "center");
    obs_data_set_default_int(s, "outline_size", 6);
    obs_data_set_default_int(s, "fill_color", 0xffffff);
    obs_data_set_default_int(s, "outline_color", 0x000000);
    obs_data_set_default_int(s, "shadow_x", 3);
    obs_data_set_default_int(s, "shadow_y", 3);
    obs_data_set_default_int(s, "shadow_opacity", 65);
}
static obs_properties_t *nativeProperties(void *) {
    obs_properties_t *p = obs_properties_create();
    obs_properties_add_text(p, "text", "Texto (controlado pelo painel)", OBS_TEXT_MULTILINE);
    obs_properties_add_text(p, "family", "Fonte", OBS_TEXT_DEFAULT);
    obs_properties_add_text(p, "style", "Estilo", OBS_TEXT_DEFAULT);
    obs_properties_add_int(p, "font_size", "Tamanho (px)", 6, 250, 1);
    obs_properties_add_int(p, "box_width", "Largura da caixa (px)", 200, 4096, 1);
    obs_properties_add_int(p, "box_height", "Altura da caixa (px)", 80, 2160, 1);
    obs_property_t *h = obs_properties_add_list(p, "align_horizontal", "Alinhamento horizontal",
                                               OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(h, "Esquerda", "left");
    obs_property_list_add_string(h, "Centro", "center");
    obs_property_list_add_string(h, "Direita", "right");
    obs_property_t *v = obs_properties_add_list(p, "align_vertical", "Alinhamento vertical",
                                               OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
    obs_property_list_add_string(v, "Em cima", "top");
    obs_property_list_add_string(v, "Centro", "center");
    obs_property_list_add_string(v, "Embaixo", "bottom");
    obs_properties_add_int(p, "outline_size", "Contorno externo (px)", 0, 40, 1);
    obs_properties_add_color(p, "fill_color", "Cor do texto");
    obs_properties_add_color(p, "outline_color", "Cor do contorno");
    obs_properties_add_int(p, "shadow_x", "Sombra X", -50, 50, 1);
    obs_properties_add_int(p, "shadow_y", "Sombra Y", -50, 50, 1);
    obs_properties_add_int(p, "shadow_opacity", "Opacidade da sombra (%)", 0, 100, 1);
    return p;
}
}

// OBS_LEGENDAS_B7_FADE: callback por quadro do OBS, sem QTimer.
static void nativeFadeTick(void *data, float seconds) {
    (void)seconds;
    auto *s = static_cast<NativeText *>(data);
    if (s && s->animating) publish(s);
}

static void registerObsLegendasNativeSource() {
    obs_source_info info = {};
    info.id = "obs_legendas_video";
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
    info.get_name = nativeName;
    info.create = nativeCreate;
    info.destroy = nativeDestroy;
    info.update = nativeUpdate;
    info.get_defaults = nativeDefaults;
    info.get_properties = nativeProperties;
    info.video_tick = nativeFadeTick;
    obs_register_source(&info);
}
