/* HR Camera Toolkit - camera control module (P1).
 *
 * The module hooks CgsGraphics::Camera::SetTransform (VA 0x4205A0) inside
 * NFS13.exe 1.5.0.0, replaces the view matrix for the main gameplay camera
 * when free-camera mode is enabled, and rebuilds the projection matrix when
 * an FOV override is active.
 *
 * Only the executable build 13,672,448 B / SHA-256 380B9AFE...F3877 is
 * supported; the hook site is byte-checked before anything is written.
 */
#ifndef HR_CAMERA_H
#define HR_CAMERA_H

#ifdef __cplusplus
extern "C" {
#endif

void hr_camera_start(void);
void hr_camera_tick(void);
void hr_camera_draw_ui(void);
int  hr_camera_is_active(void);
int  hr_camera_key_toggle_ui(void);

#ifdef __cplusplus
}
#endif

#endif /* HR_CAMERA_H */
