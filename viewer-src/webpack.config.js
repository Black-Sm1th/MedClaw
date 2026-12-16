const path = require('path');
const HtmlWebpackPlugin = require('html-webpack-plugin');
const CopyWebpackPlugin = require('copy-webpack-plugin');
const NodePolyfillPlugin = require('node-polyfill-webpack-plugin');

module.exports = (env, argv) => {
  const dev = (argv && argv.mode) === 'development';
  return {
    entry: './src/main.js',
    // Qt 5.15 WebEngine 是 Chromium 87，按 es2017 让 terser 至少别输出更新的语法。
    target: ['web', 'es2017'],
    output: {
      path: path.resolve(__dirname, 'dist'),
      filename: 'bundle.[contenthash:8].js',
      clean: true,
      // 阅片台挂在 ViewerHost 的 /cornerstone3d/ 下，publicPath 写死 '/' 会让
      // 懒加载分包跑到服务根目录、全部 404。auto 用当前 script 的地址算，目录
      // 搬到哪里都对。
      publicPath: 'auto',
    },
    resolve: {
      extensions: ['.js'],
      fallback: {
        events: require.resolve('events/'),
      },
    },
    module: {
      rules: [
        // Share the same self-contained stylesheet between the HTML head and SDK.
        { test: /\.css$/, oneOf: [
          { include: path.resolve(__dirname, 'src/style.css'), type: 'asset/source' },
          { use: ['style-loader', 'css-loader'] },
        ] },
        { test: /\.wasm$/, type: 'asset/resource' },
      ],
    },
    plugins: [
      new NodePolyfillPlugin({
        includeAliases: ['events', 'fs', 'path', 'stream', 'buffer', 'util', 'crypto'],
      }),
      new HtmlWebpackPlugin({ template: './index.html' }),
      new CopyWebpackPlugin({
        patterns: [
          {
            from: 'node_modules/@cornerstonejs/dicom-image-loader/dist/esm/decodeImageFrameWorker.js',
            to: 'workers/[name][ext]',
          },
          {
            from: 'node_modules/@cornerstonejs/dicom-image-loader/dist/esm/shared',
            to: 'workers/shared',
          },
          {
            from: 'node_modules/@cornerstonejs/dicom-image-loader/dist/esm/codecs',
            to: 'workers/codecs',
          },
          {
            // 自有 2D / 3D 缩略图，生成方式见 tests/render-viewer-thumbnails.py
            from: 'assets/presets',
            to: 'presets',
          },
        ],
      }),
    ],
    devServer: {
      host: '0.0.0.0',
      port: 3021,
      open: false,
      hot: false,
      allowedHosts: 'all',
      headers: {
        'Cross-Origin-Opener-Policy': 'same-origin',
        'Cross-Origin-Embedder-Policy': 'require-corp',
      },
      client: { overlay: false, webSocketURL: 'auto://0.0.0.0:0/ws' },
    },
    devtool: dev ? 'eval-cheap-source-map' : false,
    performance: { hints: false },
  };
};
