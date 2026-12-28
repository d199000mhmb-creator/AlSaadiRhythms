# مكتبة إيقاعات الساعدي (VST3 - ويندوز)

## البناء على GitHub
1. أنشئ مستودعاً جديداً وارفع `CMakeLists.txt` و`README.md` ومجلد `Source`.
2. من Add file ثم Create new file اكتب الاسم `.github/workflows/build.yml` والصق محتوى الملف.
3. افتح تبويب Actions وانتظر انتهاء البناء، ثم نزّل `AlSaadi-Rhythms-VST3` من Artifacts.

## التنصيب
انسخ مجلد `AlSaadi Rhythms.vst3` إلى `C:\Program Files\Common Files\VST3` ثم أعد تشغيل كيوبيز.
أضفه كـ Instrument Track.

## الاستخدام
- استورد الإيقاع، اختره، اضغط تشغيل، ثم شغّل المشروع.
- إذا كانت سرعة الإيقاع خطأ فعدّل "عدد النبضات" (انقر الرقم مرتين).
- MIDI: اسحب الزر إلى تراك المكتبة، ثم اضغط "إيقاف" حتى لا يشتغل الصوت مرتين.

الإيقاعات محفوظة في `%APPDATA%\AlSaadiRhythms`.
