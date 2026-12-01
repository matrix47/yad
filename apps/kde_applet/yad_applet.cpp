#include <KPluginFactory>
#include <Plasma/Applet>

class YadApplet : public Plasma::Applet {
    Q_OBJECT
public:
    YadApplet(QObject *parent, const KPluginMetaData &data, const QVariantList &args)
        : Plasma::Applet(parent, data, args) {}
};

K_PLUGIN_CLASS_WITH_JSON(YadApplet, "metadata.json")

#include "yad_applet.moc"
