/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import android.media.MediaCodec;
import android.media.MediaExtractor;
import android.media.MediaFormat;

import android.os.Looper;
import android.view.Surface;
import android.view.SurfaceControl;

import java.io.IOException;
import java.nio.ByteBuffer;

/** Puts a video on the screen from the shell: a layer on the root of the
 *  default display that MediaCodec decodes into, looping.  The decoder
 *  allocates the layer's buffers in the video format, which is what a video
 *  player's SurfaceView looks like to SurfaceFlinger.  The process ends, and
 *  with it the layer, after SECONDS.
 *
 *  usage: VideoLayer FILE [X Y [SECONDS [LAYER [DECODER]]]] */
public class VideoLayer {
    public static void main(String[] args) {
        try {
            run(args);
        } catch (Throwable t) {
            t.printStackTrace();
            System.exit(1);
        }
    }

    private static void run(String[] args) throws Exception {
        Looper.prepare();
        String path = args[0];
        int x = args.length > 2 ? Integer.parseInt(args[1]) : 0;
        int y = args.length > 2 ? Integer.parseInt(args[2]) : 0;
        int seconds = args.length > 3 ? Integer.parseInt(args[3]) : 10;
        int z = args.length > 4 ? Integer.parseInt(args[4]) : 100000;
        String decoder = args.length > 5 ? args[5] : null;

        MediaExtractor extractor = new MediaExtractor();
        extractor.setDataSource(path);
        MediaFormat format = null;
        for (int i = 0; i < extractor.getTrackCount(); i++) {
            MediaFormat f = extractor.getTrackFormat(i);
            if (f.getString(MediaFormat.KEY_MIME).startsWith("video/")) {
                format = f;
                extractor.selectTrack(i);
                break;
            }
        }
        if (format == null) {
            throw new IOException("no video track in " + path);
        }
        String mime = format.getString(MediaFormat.KEY_MIME);

        SurfaceControl layer = new SurfaceControl.Builder()
                .setName("VideoLayerTest")
                .setHidden(false)
                .setParent(null)
                .build();
        Surface surface = new Surface(layer);

        MediaCodec codec = decoder != null ? MediaCodec.createByCodecName(decoder)
                                           : MediaCodec.createDecoderByType(mime);
        codec.configure(format, surface, null, 0);
        codec.start();

        SurfaceControl.Transaction t = new SurfaceControl.Transaction();
        t.setPosition(layer, x, y);
        t.setLayer(layer, z);
        t.show(layer);
        t.apply();

        System.out.println("VideoLayer: " + format.getInteger(MediaFormat.KEY_WIDTH) + "x"
                + format.getInteger(MediaFormat.KEY_HEIGHT) + " at " + x + "," + y + " z " + z
                + " " + codec.getName());

        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        long frames = 0;
        boolean inputEos = false;
        boolean outputEos = false;
        long until = System.currentTimeMillis() + seconds * 1000L;
        while (System.currentTimeMillis() < until) {
            if (!inputEos) {
                int in = codec.dequeueInputBuffer(10000);
                if (in >= 0) {
                    ByteBuffer buffer = codec.getInputBuffer(in);
                    int size = extractor.readSampleData(buffer, 0);
                    if (size < 0) {
                        codec.queueInputBuffer(in, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM);
                        inputEos = true;
                    } else {
                        codec.queueInputBuffer(in, 0, size, extractor.getSampleTime(), 0);
                        extractor.advance();
                    }
                }
            }
            int out = codec.dequeueOutputBuffer(info, 10000);
            if (out >= 0) {
                boolean render = info.size > 0;
                codec.releaseOutputBuffer(out, render);
                if (render) {
                    frames++;
                    // 30 fps: the display takes one frame per vsync
                    Thread.sleep(33);
                }
                if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                    outputEos = true;
                }
            } else if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                System.out.println("VideoLayer: output " + codec.getOutputFormat());
            }
            if (inputEos && outputEos) {
                extractor.seekTo(0, MediaExtractor.SEEK_TO_PREVIOUS_SYNC);
                codec.flush();
                inputEos = false;
                outputEos = false;
            }
        }

        codec.stop();
        codec.release();
        extractor.release();
        new SurfaceControl.Transaction().remove(layer).apply();
        System.out.println("VideoLayer: " + frames + " frames rendered, layer removed");
    }
}
