#!/bin/sh
# Refresh the editable catalogs and compiled resources with Qt Linguist.
set -eu
cd "$(dirname "$0")/.."
for catalog in translations/qt/messages_*.ts; do
    language=${catalog##*/messages_}
    "${LUPDATE:-lupdate}" src/sheet -locations none -no-obsolete \
        -source-language en -target-language "${language%.ts}" -ts "$catalog"
    "${LRELEASE:-lrelease}" -nounfinished "$catalog" -qm "${catalog%.ts}.qm"
done
