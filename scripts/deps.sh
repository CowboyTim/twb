#!/bin/sh
# Builds the pinned libraries and installs the test server's Python packages,
# all under .deps/. Safe to run again; only changed parts are rebuilt.
set -eu
cd "$(dirname "$0")/.."

[ -x .deps/venv/bin/python ] || python3 -m venv .deps/venv
.deps/venv/bin/pip install --quiet --require-hashes -r tests/requirements.txt
.deps/venv/bin/pip install --quiet --require-hashes -r third_party/requirements.txt

cmake -S third_party -B .deps/build -G Ninja
cmake --build .deps/build -j 3

# The Web Platform Tests for URLs. To update, change the commit and the hashes.
wpt=db49fbe837e09ba20962e232f6cd5c5085e5cde3
mkdir -p .deps/wpt-url
while read -r hash file; do
  echo "$hash  .deps/wpt-url/$file" | sha256sum --check --status 2>/dev/null && continue
  curl -sSfL "https://raw.githubusercontent.com/web-platform-tests/wpt/$wpt/url/resources/$file" \
    -o ".deps/wpt-url/$file"
  echo "$hash  .deps/wpt-url/$file" | sha256sum --check --quiet
done <<EOF
3a3b289969b327a7801c62cc05001a441bb4b8acd64ef33c4b8b761f04640af3 urltestdata.json
644eba9d5b593df8095cfa307222f3014542ff9cc02d555f8e5660059d80470f toascii.json
84de621e5239676e59e5a3e68ef3e2b1acde9da5480a633d2ef446ef03238b76 IdnaTestV2.json
89ae496ff6318f2dd543dd738a5c179cb40bdae7c441fd5aa3015b38922c9b05 percent-encoding.json
EOF

# PngSuite, test images for PNG decoders.
if [ ! -e .deps/pngsuite/PngSuite.png ]; then
  rm -rf .deps/pngsuite
  curl -sSfL --retry 3 http://www.schaik.com/pngsuite/PngSuite-2017jul19.tgz \
    -o .deps/download/PngSuite-2017jul19.tgz
  echo "0294b244c95a8342c01b00010cf34abdcabc7c6a34fd0fe1bd963917537bfdc8" \
    " .deps/download/PngSuite-2017jul19.tgz" | sha256sum --check --quiet
  mkdir .deps/pngsuite
  tar -xzf .deps/download/PngSuite-2017jul19.tgz -C .deps/pngsuite
fi

# The html5lib tests. Those for tree construction live in the Web Platform Tests,
# with their hashes in tests/html/tree-tests.sha256.
html5lib=c5495c539ca8a79c3c5107f5f14010bcff9a35d5
wpt_html=8746bafe086e036b5e5be028ac200e4a595ef3d0
if [ "$(cat .deps/html5lib-tests/commit 2>/dev/null)" != $html5lib ]; then
  rm -rf .deps/html5lib-tests
  curl -sSfL --retry 3 https://github.com/html5lib/html5lib-tests/archive/$html5lib.tar.gz \
    -o .deps/download/html5lib-tests-$html5lib.tar.gz
  echo "b900a3c3c4b942498a8d272aebef3c113b81b2f5c4ba36eb0333a642e937f622" \
    " .deps/download/html5lib-tests-$html5lib.tar.gz" | sha256sum --check --quiet
  mkdir .deps/html5lib-tests
  tar -xzf .deps/download/html5lib-tests-$html5lib.tar.gz -C .deps/html5lib-tests \
    --strip-components=1
  echo $html5lib >.deps/html5lib-tests/commit
fi
if ! (cd .deps/html5lib-tests/tree-construction 2>/dev/null &&
    sha256sum --check --status "$OLDPWD/tests/html/tree-tests.sha256" 2>/dev/null); then
  rm -rf .deps/html5lib-tests/tree-construction
  mkdir .deps/html5lib-tests/tree-construction
  while read -r _ file; do
    echo "url = https://raw.githubusercontent.com/web-platform-tests/wpt/$wpt_html/html/syntax/parsing/resources/$file"
    echo "output = .deps/html5lib-tests/tree-construction/$file"
  done <tests/html/tree-tests.sha256 | curl -sSf --retry 3 --config -
  (cd .deps/html5lib-tests/tree-construction &&
    sha256sum --check --quiet "$OLDPWD/tests/html/tree-tests.sha256")
fi

# test262, the tests of the JavaScript standard. After an update, also rewrite
# tests/js/test262_expected.txt with `test262 --update`.
test262=3bdf15a6e251c469fea90cc613486b84272785a7
if [ "$(cat .deps/test262/commit 2>/dev/null)" != $test262 ]; then
  rm -rf .deps/test262
  curl -sSfL --retry 3 https://github.com/tc39/test262/archive/$test262.tar.gz \
    -o .deps/download/test262-$test262.tar.gz
  echo "85e9e9fecb4ccfcb45271d563a928643750b6b6a556a97d8571f934999956dd6" \
    " .deps/download/test262-$test262.tar.gz" | sha256sum --check --quiet
  mkdir .deps/test262
  tar -xzf .deps/download/test262-$test262.tar.gz -C .deps/test262 --strip-components=1
  echo $test262 >.deps/test262/commit
fi

# The Web Platform Tests that tests/wpt/run.py runs in the browser. git checks
# that the content fits the commit. After an update, also rewrite
# tests/wpt/expected.txt with `run.py --update`.
if [ "$(git -C .deps/wpt rev-parse HEAD 2>/dev/null)" != $wpt_html ] || [ ! -d .deps/wpt/workers ]; then
  rm -rf .deps/wpt
  git init --quiet .deps/wpt
  (cd .deps/wpt
    git remote add origin https://github.com/web-platform-tests/wpt.git
    git sparse-checkout set --no-cone '/resources/*.js' '/common/*.js' /dom/ /domparsing/ /webstorage/ \
      /html/webappapis/timers/ /html/webappapis/microtask-queuing/ /html/webappapis/structured-clone/ \
      /html/webappapis/atob/ /html/semantics/forms/ /html/browsers/history/the-history-interface/ \
      /html/browsers/history/the-location-interface/ /url/ /fetch/ /FileAPI/ \
      /content-security-policy/ /trusted-types/ /sanitizer-api/ /subresource-integrity/ /cors/ /referrer-policy/ \
      /x-frame-options/ /html/semantics/embedded-content/the-iframe-element/ /common/ /tools/ /config.json '/resources/*' \
      /mathml/support/ /reporting/resources/ /fonts/ /css/support/ /css/reference/ /css/CSS2/ /css/cssom-view/ \
      /intersection-observer/ /resize-observer/ /css/css-align/ /css/css-animations/ /css/css-backgrounds/ /css/css-display/ /css/css-flexbox/ /css/css-fonts/ \
      /css/css-grid/ /css/css-images/ /css/css-overflow/ /css/css-position/ /css/css-sizing/ /css/css-tables/ \
      /css/css-transforms/ /css/css-transitions/ /css/css-values/ /html/canvas/ /images/ /svg/ /web-animations/ \
      /css/css-font-loading/ /css/css-cascade/ /css/css-color/ /css/css-conditional/ /css/css-easing/ /css/css-masking/ \
      /css/css-text-decor/ /css/css-ui/ /css/css-variables/ /css/compositing/ /css/filter-effects/ /css/mediaqueries/ \
      /css/selectors/ /css/geometry/ /css/cssom/ /css/css-nesting/ /css/css-syntax/ \
      /shadow-dom/ /custom-elements/ /css/css-shadow/ /html/resources/ /import-maps/ \
      /webmessaging/ /html/infrastructure/safe-passing-of-structured-data/ /css/css-properties-values-api/ \
      /selection/ /editing/ /websockets/ /workers/ /streams/ /compression/ /encoding/ /xhr/resources/utf16-bom.json /media/test-av-384k-44100Hz-1ch-320x240-30fps-10kfr.webm \
      /service-workers/service-worker/resources/test-helpers.sub.js
    git fetch --quiet --depth 1 --filter=blob:none origin $wpt_html
    git -c advice.detachedHead=false checkout --quiet FETCH_HEAD)
fi
