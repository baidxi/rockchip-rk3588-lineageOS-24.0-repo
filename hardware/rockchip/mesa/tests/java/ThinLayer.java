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

import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.PixelFormat;

import android.view.Surface;
import android.view.SurfaceControl;

/** Puts a small, buffer-backed layer on the screen from the shell: what a
 *  divider or a progress bar of an application looks like to
 *  SurfaceFlinger.  The process ends, and with it the layer, after SECONDS.
 *
 *  usage: ThinLayer X Y WIDTH HEIGHT [SECONDS [LAYER]] */
public class ThinLayer {
    public static void main(String[] args) throws Exception {
        int x = Integer.parseInt(args[0]);
        int y = Integer.parseInt(args[1]);
        int width = Integer.parseInt(args[2]);
        int height = Integer.parseInt(args[3]);
        int seconds = args.length > 4 ? Integer.parseInt(args[4]) : 10;
        int z = args.length > 5 ? Integer.parseInt(args[5]) : 100001;

        SurfaceControl layer = new SurfaceControl.Builder()
                .setName("ThinLayerTest")
                .setBufferSize(width, height)
                .setFormat(PixelFormat.RGBA_8888)
                .setHidden(false)
                .setParent(null)
                .build();
        Surface surface = new Surface(layer);
        Canvas canvas = surface.lockCanvas(null);
        canvas.drawColor(Color.argb(255, 255, 60, 60));
        surface.unlockCanvasAndPost(canvas);

        SurfaceControl.Transaction t = new SurfaceControl.Transaction();
        t.setPosition(layer, x, y);
        t.setLayer(layer, z);
        t.show(layer);
        t.apply();
        System.out.println("ThinLayer: " + width + "x" + height + " at " + x + "," + y + " z " + z);

        Thread.sleep(seconds * 1000L);
        new SurfaceControl.Transaction().remove(layer).apply();
        surface.release();
        System.out.println("ThinLayer: removed");
    }
}
