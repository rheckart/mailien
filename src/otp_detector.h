#pragma once

#include "mail_types.h"

#include <QString>

class OtpDetector {
public:
    static QString extractCode(const QString &subject,
                               const QString &bodyText,
                               const QString &bodyHtml = {},
                               const QString &snippet = {});

    static QString extractCode(const MessageRecord &message);
};
