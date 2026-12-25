#pragma once
// [menu-i18n] 13 languages integrated in Demon's Souls Remake PS5 for the in-game F1 Archstone menu.
// Index order: 0=en, 1=fr, 2=es, 3=de, 4=it, 5=pt, 6=pl, 7=nl, 8=ru, 9=ja, 10=ko, 11=zh-Hans, 12=zh-Hant.
// Lookup key is the original French string used throughout DisplayWindow.cpp.
// Any untranslated/legacy string falls back to English (or the key itself).

#include <array>
#include <cctype>
#include <cstring>
#include <string_view>
#include <unordered_map>

namespace MenuI18n {

constexpr int kLangCount = 13;

inline constexpr const char* const kLangNames[kLangCount] = {
    "English", "Français", "Español", "Deutsch", "Italiano", "Português",
    "Polski", "Nederlands", "Русский", "日本語", "한국어", "简体中文", "繁體中文"
};

inline int ParseEnvLang(const char* v) {
    if (!v || !*v) return 0;
    auto eq2 = [&](char a, char b) {
        return std::tolower(static_cast<unsigned char>(v[0])) == a &&
               std::tolower(static_cast<unsigned char>(v[1])) == b;
    };
    if (eq2('f', 'r')) return 1;
    if (eq2('e', 's')) return 2;
    if (eq2('d', 'e')) return 3;
    if (eq2('i', 't')) return 4;
    if (eq2('p', 't')) return 5;
    if (eq2('p', 'l')) return 6;
    if (eq2('n', 'l')) return 7;
    if (eq2('r', 'u')) return 8;
    if (eq2('j', 'a')) return 9;
    if (eq2('k', 'o')) return 10;
    if (eq2('z', 'h')) {
        if (std::strstr(v, "Hant") || std::strstr(v, "hant") || std::strstr(v, "TW") || std::strstr(v, "HK")) return 12;
        return 11;
    }
    return 0;
}

struct Entry {
    const char* key; // French source key in DisplayWindow.cpp
    const char* tr[kLangCount]; // en, fr, es, de, it, pt, pl, nl, ru, ja, ko, zh-Hans, zh-Hant
};

inline const Entry kTable[] = {
    // Tabs
    { "Graphismes", { "Graphics", "Graphismes", "Gráficos", "Grafik", "Grafica", "Gráficos", "Grafika", "Grafisch", "Графика", "グラフィック", "그래픽", "画面", "畫面" } },
    { "Audio", { "Audio", "Audio", "Audio", "Audio", "Audio", "Áudio", "Dźwięk", "Audio", "Звук", "オーディオ", "오디오", "音频", "音訊" } },
    { "Jeu", { "Game", "Jeu", "Juego", "Spiel", "Gioco", "Jogo", "Gra", "Spel", "Игра", "ゲーム", "게임", "游戏", "遊戲" } },
    { "Commandes", { "Controls", "Commandes", "Controles", "Steuerung", "Comandi", "Controles", "Sterowanie", "Besturing", "Управление", "操作", "조작", "控制", "控制" } },
    { "Debug", { "Debug", "Debug", "Depuración", "Debug", "Debug", "Depuração", "Debug", "Debug", "Отладка", "デバッグ", "디버그", "调试", "除錯" } },

    // Sections
    { "Résolution et mise à l’échelle", { "Resolution and scaling", "Résolution et mise à l’échelle", "Resolución y escalado", "Auflösung und Skalierung", "Risoluzione e scaling", "Resolução e escala", "Rozdzielczość i skalowanie", "Resolutie en schaling", "Разрешение и масштабирование", "解像度とスケーリング", "해상도 및 스케일링", "分辨率与缩放", "解析度與縮放" } },
    { "Textures", { "Textures", "Textures", "Texturas", "Texturen", "Texture", "Texturas", "Tekstury", "Textures", "Текстуры", "テクスチャ", "텍스처", "纹理", "紋理" } },
    { "Lumière et relief", { "Light and relief", "Lumière et relief", "Iluminación y relieve", "Licht und Relief", "Luce e rilievo", "Iluminação e relevo", "Światło i relief", "Licht en reliëf", "Освещение и рельеф", "ライティングと凹凸", "조명 및 질감", "光照与凹凸", "光照與凹凸" } },
    { "Fréquence", { "Frame rate", "Fréquence", "Frecuencia", "Bildrate", "Frequenza", "Taxa de quadros", "Płynność", "Beeldsnelheid", "Частота кадров", "フレームレート", "프레임 속도", "帧率", "幀率" } },
    { "Génération d’images", { "Frame generation", "Génération d’images", "Generación de fotogramas", "Frame-Generierung", "Generazione fotogrammi", "Geração de quadros", "Generowanie klatek", "Frame-generatie", "Генерация кадров", "フレーム生成", "프레임 생성", "帧生成", "幀生成" } },
    { "Volume", { "Volume", "Volume", "Volumen", "Lautstärke", "Volume", "Volume", "Głośność", "Volume", "Громкость", "音量", "볼륨", "音量", "音量" } },
    { "Sortie", { "Output", "Sortie", "Salida", "Ausgabe", "Uscita", "Saída", "Wyjście", "Uitvoer", "Вывод", "出力", "출력", "输出", "輸出" } },
    { "Manette", { "Controller", "Manette", "Mando", "Controller", "Controller", "Controle", "Kontroler", "Controller", "Геймпад", "コントローラー", "컨트롤러", "手柄", "手把" } },
    { "Clavier et souris", { "Keyboard and mouse", "Clavier et souris", "Teclado y ratón", "Tastatur und Maus", "Tastiera e mouse", "Teclado e mouse", "Klawiatura i mysz", "Toetsenbord en muis", "Клавиатура и мышь", "キーボードとマウス", "키보드 및 마우스", "键盘与鼠标", "鍵盤與滑鼠" } },
    { "Menu Archstone", { "Archstone menu", "Menu Archstone", "Menú Archstone", "Archstone-Menü", "Menu Archstone", "Menu Archstone", "Menu Archstone", "Archstone-menu", "Меню Archstone", "Archstoneメニュー", "Archstone 메뉴", "Archstone 菜单", "Archstone 選單" } },
    { "Interface", { "Interface", "Interface", "Interfaz", "Oberfläche", "Interfaccia", "Interface", "Interfejs", "Interface", "Интерфейс", "インターフェース", "인터페이스", "界面", "介面" } },
    { "Session", { "Session", "Session", "Sesión", "Sitzung", "Sessione", "Sessão", "Sesja", "Sessie", "Сеанс", "セッション", "세션", "会话", "工作階段" } },
    { "Mesures", { "Measurements", "Mesures", "Mediciones", "Messwerte", "Misure", "Medições", "Pomiary", "Metingen", "Показатели", "計測", "측정", "性能监控", "效能監控" } },
    { "Moteur", { "Engine", "Moteur", "Motor", "Engine", "Motore", "Motor", "Silnik", "Engine", "Движок", "エンジン", "엔진", "引擎", "引擎" } },

    // Graphics row labels
    { "Préréglage", { "Preset", "Préréglage", "Preajuste", "Voreinstellung", "Predefinito", "Predefinição", "Ustawienie wstępne", "Voorinstelling", "Пресет", "プリセット", "프리셋", "预设", "預設" } },
    { "Résolution de sortie", { "Output resolution", "Résolution de sortie", "Resolución de salida", "Ausgabeauflösung", "Risoluzione di uscita", "Resolução de saída", "Rozdzielczość wyjściowa", "Uitvoerresolutie", "Выходное разрешение", "出力解像度", "출력 해상도", "输出分辨率", "輸出解析度" } },
    { "Mode d’affichage", { "Display mode", "Mode d’affichage", "Modo de pantalla", "Anzeigemodus", "Modalità schermo", "Modo de exibição", "Tryb wyświetlania", "Weergavemodus", "Режим экрана", "表示モード", "화면 모드", "显示模式", "顯示模式" } },
    { "Reconstruction", { "Upscaler", "Reconstruction", "Reescalado", "Upscaler", "Upscaler", "Upscaler", "Skalowanie", "Upscaler", "Апскейлер", "アップスケーラー", "업스케일러", "超分辨率", "超解析度" } },
    { "Mode DLSS", { "DLSS mode", "Mode DLSS", "Modo DLSS", "DLSS-Modus", "Modalità DLSS", "Modo DLSS", "Tryb DLSS", "DLSS-modus", "Режим DLSS", "DLSSモード", "DLSS 모드", "DLSS 模式", "DLSS 模式" } },
    { "Mode FSR", { "FSR mode", "Mode FSR", "Modo FSR", "FSR-Modus", "Modalità FSR", "Modo FSR", "Tryb FSR", "FSR-modus", "Режим FSR", "FSRモード", "FSR 모드", "FSR 模式", "FSR 模式" } },
    { "Modèle DLSS", { "DLSS model", "Modèle DLSS", "Modelo DLSS", "DLSS-Modell", "Modello DLSS", "Modelo DLSS", "Model DLSS", "DLSS-model", "Модель DLSS", "DLSSモデル", "DLSS 모델", "DLSS 模型", "DLSS 模型" } },
    { "Résolution 3D", { "3D resolution", "Résolution 3D", "Resolución 3D", "3D-Auflösung", "Risoluzione 3D", "Resolução 3D", "Rozdzielczość 3D", "3D-resolutie", "3D-разрешение", "3D解像度", "3D 해상도", "3D 渲染分辨率", "3D 渲染解析度" } },
    { "Netteté FSR", { "FSR sharpness", "Netteté FSR", "Nitidez FSR", "FSR-Schärfe", "Nitidezza FSR", "Nitidez FSR", "Ostrość FSR", "FSR-scherpte", "Резкость FSR", "FSRシャープネス", "FSR 선명도", "FSR 锐度", "FSR 銳利度" } },
    { "Finesse des textures", { "Texture sharpness", "Finesse des textures", "Nitidez de texturas", "Texturschärfe", "Nitidezza texture", "Nitidez das texturas", "Ostrość tekstur", "Textuurscherpte", "Чёткость текстур", "テクスチャ精細度", "텍스처 선명도", "纹理清晰度", "紋理清晰度" } },
    { "Qualité des textures", { "Texture quality", "Qualité des textures", "Calidad de texturas", "Texturqualität", "Qualità texture", "Qualidade das texturas", "Jakość tekstur", "Textuurkwaliteit", "Качество текстур", "テクスチャ品質", "텍스처 품질", "纹理质量", "紋理品質" } },
    { "Filtrage anisotrope", { "Anisotropic filtering", "Filtrage anisotrope", "Filtrado anisotrópico", "Anisotrope Filterung", "Filtro anisotropico", "Filtragem anisotrópica", "Filtrowanie anizotropowe", "Anisotrope filtering", "Анизотропная фильтрация", "異方性フィルタリング", "이방성 필터링", "各向异性过滤", "非等向性過濾" } },
    { "Relief (tessellation)", { "Relief (tessellation)", "Relief (tessellation)", "Relieve (teselación)", "Relief (Tessellation)", "Rilievo (tessellation)", "Relevo (tesselação)", "Relief (teselacja)", "Reliëf (tessellation)", "Рельеф (тесселяция)", "凹凸 (テッセレーション)", "질감 (테셀레이션)", "凹凸 (曲面细分)", "凹凸 (曲面細分)" } },
    { "Ombres des lumières", { "Light shadows", "Ombres des lumières", "Sombras de luces", "Lichtschatten", "Ombre luci", "Sombras de luzes", "Cienie świateł", "Lichtschaduwen", "Тени от ламп", "ライトの影", "조명 그림자", "光源阴影", "光源陰影" } },
    { "Ombres du soleil", { "Sun shadows", "Ombres du soleil", "Sombras del sol", "Sonnenschatten", "Ombre del sole", "Sombras do sol", "Cienie słoneczne", "Zonneschaduwen", "Солнечные тени", "太陽の影", "태양 그림자", "太阳阴影", "太陽陰影" } },
    { "Ombres de contact", { "Contact shadows", "Ombres de contact", "Sombras de contacto", "Kontaktschatten", "Ombre di contatto", "Sombras de contato", "Cienie kontaktowe", "Contactschaduwen", "Контактные тени", "コンタクトシャドウ", "접촉 그림자", "接触阴影", "接觸陰影" } },
    { "Ombrage ambiant", { "Ambient shading", "Ombrage ambiant", "Oclusión ambiental", "Umgebungsverdeckung", "Occlusione ambientale", "Oclusão ambiental", "Cieniowanie otoczenia", "Omgevingsocclusie", "Фоновое затенение", "アンビエント遮蔽", "주변광 차폐", "环境光遮蔽", "環境光遮蔽" } },
    { "Flou de mouvement", { "Motion blur", "Flou de mouvement", "Desenfoque de movimiento", "Bewegungsunschärfe", "Motion blur", "Desfoque de movimento", "Rozmycie ruchu", "Bewegingsonscherpte", "Размытие в движении", "モーションブラー", "모션 블러", "动态模糊", "動態模糊" } },
    { "Limite d’images", { "Frame rate limit", "Limite d’images", "Límite de FPS", "FPS-Limit", "Limite FPS", "Limite de FPS", "Limit klatek", "FPS-limiet", "Лимит FPS", "フレームレート上限", "프레임 제한", "帧率上限", "幀率上限" } },
    { "Synchronisation verticale", { "Vertical sync", "Synchronisation verticale", "Sincronización vertical", "Vertikale Synchronisation", "Sincronia verticale", "Sincronização vertical", "Synchronizacja pionowa", "Verticale synchronisatie", "Вертикальная синхронизация", "垂直同期 (V-Sync)", "수직 동기화", "垂直同步", "垂直同步" } },
    { "Technologie (F2)", { "Technology (F2)", "Technologie (F2)", "Tecnología (F2)", "Technologie (F2)", "Tecnologia (F2)", "Tecnologia (F2)", "Technologia (F2)", "Technologie (F2)", "Технология (F2)", "方式 (F2)", "기술 (F2)", "技术 (F2)", "技術 (F2)" } },
    { "Multiplicateur", { "Multiplier", "Multiplicateur", "Multiplicador", "Multiplikator", "Moltiplicatore", "Multiplicador", "Mnożnik", "Vermenigvuldiger", "Множитель", "倍率", "배율", "倍率", "倍率" } },

    // Audio / Controls / Game / Debug row labels
    { "Volume général", { "Master volume", "Volume général", "Volumen general", "Gesamtlautstärke", "Volume generale", "Volume geral", "Głośność główna", "Hoofdvolume", "Общая громкость", "マスター音量", "마스터 볼륨", "主音量", "主音量" } },
    { "Musique", { "Music", "Musique", "Música", "Musik", "Musica", "Música", "Muzyka", "Muziek", "Музыка", "音楽", "음악", "音乐", "音樂" } },
    { "Voix", { "Voice", "Voix", "Voces", "Stimmen", "Voci", "Vozes", "Głosy", "Stemmen", "Голоса", "ボイス", "음성", "语音", "語音" } },
    { "Périphérique de sortie", { "Output device", "Périphérique de sortie", "Dispositivo de salida", "Ausgabegerät", "Dispositivo di uscita", "Dispositivo de saída", "Urządzenie wyjściowe", "Uitvoerapparaat", "Устройство вывода", "出力デバイス", "출력 장치", "输出设备", "輸出裝置" } },
    { "Disposition des haut-parleurs", { "Speaker layout", "Disposition des haut-parleurs", "Disposición de altavoces", "Lautsprecheranordnung", "Disposizione altoparlanti", "Configuração de alto-falantes", "Układ głośników", "Luidsprekerindeling", "Конфигурация динамиков", "スピーカー構成", "스피커 구성", "扬声器布局", "揚聲器配置" } },
    { "Haut-parleur de la manette", { "Controller speaker", "Haut-parleur de la manette", "Altavoz del mando", "Controller-Lautsprecher", "Altoparlante controller", "Alto-falante do controle", "Głośnik kontrolera", "Controllerluidspreker", "Динамик геймпада", "コントローラースピーカー", "컨트롤러 스피커", "手柄扬声器", "手把揚聲器" } },
    { "Vitesse caméra", { "Camera speed", "Vitesse caméra", "Velocidad de cámara", "Kamerageschwindigkeit", "Velocità telecamera", "Velocidade da câmera", "Prędkość kamery", "Camerasnelheid", "Скорость камеры", "カメラ速度", "카메라 속도", "视角速度", "視角速度" } },
    { "Inverser l’axe vertical", { "Invert vertical axis", "Inverser l’axe vertical", "Invertir eje vertical", "Vertikale Achse umkehren", "Inverti asse verticale", "Inverter eixo vertical", "Odwróć oś pionową", "Verticale as omkeren", "Инверсия вертикальной оси", "上下反転", "상하 반전", "反转垂直视角", "反轉垂直視角" } },
    { "Zone morte stick gauche", { "Left stick dead zone", "Zone morte stick gauche", "Zona muerta stick izquierdo", "Totzone linker Stick", "Zona morta stick sinistro", "Zona morta analógico esq.", "Martwa strefa lewego drążka", "Dode zone linkerstick", "Мёртвая зона левого стика", "左スティックデッドゾーン", "왼쪽 스틱 데드존", "左摇杆死区", "左搖桿死區" } },
    { "Zone morte stick droit", { "Right stick dead zone", "Zone morte stick droit", "Zona muerta stick derecho", "Totzone rechter Stick", "Zona morta stick destro", "Zona morta analógico dir.", "Martwa strefa prawego drążka", "Dode zone rechterstick", "Мёртвая зона правого стика", "右スティックデッドゾーン", "오른쪽 스틱 데드존", "右摇杆死区", "右搖桿死區" } },
    { "Vibrations", { "Vibration", "Vibrations", "Vibración", "Vibration", "Vibrazione", "Vibração", "Wibracje", "Trillingen", "Вибрация", "振動", "진동", "震动", "震動" } },
    { "Gâchettes adaptatives", { "Adaptive triggers", "Gâchettes adaptatives", "Gatillos adaptativos", "Adaptive Trigger", "Grilletti adattivi", "Gatilhos adaptáveis", "Adaptacyjne spusty", "Adaptieve triggers", "Адаптивные триггеры", "アダプティブトリガー", "적응형 트리거", "自适应扳机", "自適應扳機" } },
    { "Sensibilité souris", { "Mouse sensitivity", "Sensibilité souris", "Sensibilidad del ratón", "Mausempfindlichkeit", "Sensibilità mouse", "Sensibilidade do mouse", "Czułość myszy", "Muisgevoeligheid", "Чувствительность мыши", "マウス感度", "마우스 감도", "鼠标灵敏度", "滑鼠靈敏度" } },
    { "Ouvrir ce menu", { "Open menu", "Ouvrir ce menu", "Abrir este menú", "Menü öffnen", "Apri menu", "Abrir menu", "Otwórz menu", "Menu openen", "Открыть меню", "メニューを開く", "메뉴 열기", "打开此菜单", "開啟此選單" } },
    { "Langue du menu", { "Menu language", "Langue du menu", "Idioma del menú", "Menüsprache", "Lingua del menu", "Idioma do menu", "Język menu", "Menutaal", "Язык меню", "メニュー言語", "메뉴 언어", "菜单语言", "選單語言" } },
    { "Taille du menu", { "Menu size", "Taille du menu", "Tamaño del menú", "Menügröße", "Dimensione menu", "Tamanho do menu", "Rozmiar menu", "Menugrootte", "Размер меню", "メニューサイズ", "메뉴 크기", "菜单大小", "選單大小" } },
    { "Menu compact", { "Compact menu", "Menu compact", "Menú compacto", "Kompaktes Menü", "Menu compatto", "Menu compacto", "Kompaktowe menu", "Compact menu", "Компактное меню", "コンパクトメニュー", "컴팩트 메뉴", "紧凑菜单", "精簡選單" } },
    { "Compteur fps", { "FPS counter", "Compteur fps", "Contador de FPS", "FPS-Zähler", "Contatore FPS", "Contador de FPS", "Licznik FPS", "FPS-teller", "Счётчик FPS", "FPSカウンター", "FPS 카운터", "帧率显示", "幀率顯示" } },
    { "Position du compteur", { "Counter position", "Position du compteur", "Posición del contador", "Zählerposition", "Posizione contatore", "Posição do contador", "Pozycja licznika", "Positie teller", "Позиция счётчика", "カウンター位置", "카운터 위치", "显示位置", "顯示位置" } },
    { "Redémarrer le jeu", { "Restart game", "Redémarrer le jeu", "Reiniciar el juego", "Spiel neu starten", "Riavvia gioco", "Reiniciar o jogo", "Uruchom ponownie", "Spel herstarten", "Перезапустить игру", "ゲームを再起動", "게임 재시작", "重启游戏", "重新啟動遊戲" } },
    { "Fermer le jeu", { "Quit game", "Fermer le jeu", "Salir del juego", "Spiel beenden", "Esci dal gioco", "Sair do jogo", "Zakończ grę", "Spel afsluiten", "Выйти из игры", "ゲームを終了", "게임 종료", "退出游戏", "結束遊戲" } },
    { "Overlay détaillé", { "Detailed overlay", "Overlay détaillé", "Overlay detallado", "Detailliertes Overlay", "Overlay dettagliato", "Overlay detalhado", "Szczegółowa nakładka", "Gedetailleerde overlay", "Подробный оверлей", "詳細オーバーレイ", "상세 오버레이", "详细叠加层", "詳細疊加層" } },
    { "Images par seconde", { "Frames per second", "Images par seconde", "Imágenes por segundo", "Bilder pro Sekunde", "Fotogrammi al secondo", "Quadros por segundo", "Klatki na sekundę", "Beelden per seconde", "Кадров в секунду", "フレーム/秒", "초당 프레임", "每秒帧数", "每秒幀數" } },
    { "Temps d’image", { "Frame time", "Temps d’image", "Tiempo de fotograma", "Framezeit", "Tempo fotogramma", "Tempo de quadro", "Czas klatki", "Frametijd", "Время кадра", "フレーム時間", "프레임 시간", "帧时间", "幀時間" } },
    { "1 % le plus lent", { "Slowest 1%", "1 % le plus lent", "1% más lento", "Langsamste 1%", "1% più lento", "1% mais lento", "Najwolniejsze 1%", "Traagste 1%", "1% самых медленных", "下位1%", "하위 1%", "1% 低帧", "1% 低幀" } },
    { "Taille de la fenêtre", { "Window size", "Taille de la fenêtre", "Tamaño de ventana", "Fenstergröße", "Dimensione finestra", "Tamanho da janela", "Rozmiar okna", "Venstergrootte", "Размер окна", "ウィンドウサイズ", "창 크기", "窗口大小", "視窗大小" } },
    { "Journal de performances", { "Performance log", "Journal de performances", "Registro de rendimiento", "Leistungsprotokoll", "Log prestazioni", "Registro de desempenho", "Dziennik wydajności", "Prestatielogboek", "Журнал производительности", "パフォーマンスログ", "성능 로그", "性能日志", "效能日誌" } },
    { "Attente active des cœurs", { "Core spin-wait", "Attente active des cœurs", "Espera activa de núcleos", "Kern-Spin-Wait", "Attesa attiva core", "Espera ativa de núcleos", "Aktywne czekanie rdzeni", "Core spin-wait", "Активное ожидание ядер", "コアスピン待機", "코어 스핀 대기", "核心自旋等待", "核心自旋等待" } },
    { "Pages GPU 4 Kio", { "4 KiB GPU pages", "Pages GPU 4 Kio", "Páginas GPU 4 KiB", "4-KiB-GPU-Seiten", "Pagine GPU 4 KiB", "Páginas GPU 4 KiB", "Strony GPU 4 KiB", "4 KiB GPU-pagina's", "Страницы GPU 4 КиБ", "4 KiB GPUページ", "4 KiB GPU 페이지", "4 KiB GPU 页", "4 KiB GPU 頁" } },

    // Values & choices
    { "Bas", { "Low", "Bas", "Bajo", "Niedrig", "Basso", "Baixo", "Niskie", "Laag", "Низкое", "低", "낮음", "低", "低" } },
    { "Moyen", { "Medium", "Moyen", "Medio", "Mittel", "Medio", "Médio", "Średnie", "Gemiddeld", "Среднее", "中", "중간", "中", "中" } },
    { "Élevé", { "High", "Élevé", "Alto", "Hoch", "Alto", "Alto", "Wysokie", "Hoog", "Высокое", "高", "높음", "高", "高" } },
    { "Personnalisé", { "Custom", "Personnalisé", "Personalizado", "Benutzerdefiniert", "Personalizzato", "Personalizado", "Własne", "Aangepast", "Свои", "カスタム", "사용자 지정", "自定义", "自訂" } },
    { "Automatique", { "Automatic", "Automatique", "Automático", "Automatisch", "Automatico", "Automático", "Automatycznie", "Automatisch", "Авто", "自動", "자동", "自动", "自動" } },
    { "Plein écran sans bordure", { "Borderless fullscreen", "Plein écran sans bordure", "Pantalla completa sin bordes", "Randloser Vollbildmodus", "Schermo intero senza bordi", "Tela cheia sem bordas", "Pełny ekran bez ramek", "Randloos volledig scherm", "Без рамки", "ボーダレス全画面", "테두리 없는 전체 화면", "无边框全屏", "無邊框全螢幕" } },
    { "Fenêtré", { "Windowed", "Fenêtré", "Ventana", "Fenster", "Finestra", "Janela", "W oknie", "Venster", "В окне", "ウィンドウ", "창 모드", "窗口", "視窗" } },
    { "Natif (TAA)", { "Native (TAA)", "Natif (TAA)", "Nativo (TAA)", "Nativ (TAA)", "Nativo (TAA)", "Nativo (TAA)", "Natywny (TAA)", "Natief (TAA)", "Нативный (TAA)", "ネイティブ (TAA)", "네이티브 (TAA)", "原生 (TAA)", "原生 (TAA)" } },
    { "Qualité", { "Quality", "Qualité", "Calidad", "Qualität", "Qualità", "Qualidade", "Jakość", "Kwaliteit", "Качество", "クオリティ", "품질", "质量", "品質" } },
    { "Équilibré", { "Balanced", "Équilibré", "Equilibrado", "Ausgeglichen", "Bilanciato", "Equilibrado", "Zrównoważony", "Gebalanceerd", "Баланс", "バランス", "균형", "平衡", "平衡" } },
    { "Ultra qualité", { "Ultra quality", "Ultra qualité", "Ultra calidad", "Ultra-Qualität", "Ultra qualità", "Ultra qualidade", "Ultra jakość", "Ultra kwaliteit", "Ультра качество", "ウルトラクオリティ", "울트라 품질", "超高质量", "超高品質" } },
    { "Ultra performance", { "Ultra performance", "Ultra performance", "Ultra rendimiento", "Ultra-Leistung", "Ultra prestazioni", "Ultra desempenho", "Ultra wydajność", "Ultra prestaties", "Ультра производительность", "ウルトラパフォーマンス", "울트라 성능", "超级性能", "超級效能" } },
    { "DLAA (natif)", { "DLAA (native)", "DLAA (natif)", "DLAA (nativo)", "DLAA (nativ)", "DLAA (nativo)", "DLAA (nativo)", "DLAA (natywny)", "DLAA (natief)", "DLAA (натив)", "DLAA (ネイティブ)", "DLAA (네이티브)", "DLAA (原生)", "DLAA (原生)" } },
    { "FSR AA natif", { "FSR Native AA", "FSR AA natif", "FSR AA nativo", "FSR Nativ-AA", "FSR AA nativo", "FSR AA nativo", "FSR natywne AA", "FSR Native AA", "FSR Нативное AA", "FSRネイティブAA", "FSR 네이티브 AA", "FSR 原生抗锯齿", "FSR 原生反鋸齒" } },
    { "Recommandé", { "Recommended", "Recommandé", "Recomendado", "Empfohlen", "Consigliato", "Recomendado", "Zalecany", "Aanbevolen", "Рекомендуется", "推奨", "권장", "推荐", "推薦" } },
    { "Désactivé", { "Off", "Désactivé", "Desactivado", "Aus", "Disattivato", "Desativado", "Wył.", "Uit", "Выкл.", "オフ", "끄기", "关", "關" } },
    { "Désactivée", { "Off", "Désactivée", "Desactivada", "Aus", "Disattivata", "Desativada", "Wył.", "Uit", "Выкл.", "オフ", "끄기", "关", "關" } },
    { "Adaptatif", { "Adaptive", "Adaptatif", "Adaptativo", "Adaptiv", "Adattivo", "Adaptativo", "Adaptacyjny", "Adaptief", "Адаптивный", "可変", "가변", "自适应", "自適應" } },
    { "Très nette", { "Very sharp", "Très nette", "Muy nítida", "Sehr scharf", "Molto nitida", "Muito nítida", "Bardzo ostre", "Zeer scherp", "Очень чёткие", "非常にシャープ", "매우 선명", "非常清晰", "非常清晰" } },
    { "Nette", { "Sharp", "Nette", "Nítida", "Scharf", "Nitida", "Nítida", "Ostre", "Scherp", "Чёткие", "シャープ", "선명", "清晰", "清晰" } },
    { "Douce", { "Soft", "Douce", "Suave", "Weich", "Morbida", "Suave", "Miękkie", "Zacht", "Мягкие", "ソフト", "부드러움", "柔和", "柔和" } },
    { "Très douce", { "Very soft", "Très douce", "Muy suave", "Sehr weich", "Molto morbida", "Muito suave", "Bardzo miękkie", "Zeer zacht", "Очень мягкие", "非常にソフト", "매우 부드러움", "非常柔和", "非常柔和" } },
    { "Max (PS5)", { "Max (PS5)", "Max (PS5)", "Máx. (PS5)", "Max (PS5)", "Max (PS5)", "Máx. (PS5)", "Maks. (PS5)", "Max (PS5)", "Макс. (PS5)", "最大 (PS5)", "최대 (PS5)", "最高 (PS5)", "最高 (PS5)" } },
    { "Haute (8 Go)", { "High (8 GB)", "Haute (8 Go)", "Alta (8 GB)", "Hoch (8 GB)", "Alta (8 GB)", "Alta (8 GB)", "Wysokie (8 GB)", "Hoog (8 GB)", "Высокое (8 ГБ)", "高 (8 GB)", "높음 (8 GB)", "高 (8 GB)", "高 (8 GB)" } },
    { "Moyenne (6 Go)", { "Medium (6 GB)", "Moyenne (6 Go)", "Media (6 GB)", "Mittel (6 GB)", "Media (6 GB)", "Média (6 GB)", "Średnie (6 GB)", "Gemiddeld (6 GB)", "Среднее (6 ГБ)", "中 (6 GB)", "중간 (6 GB)", "中 (6 GB)", "中 (6 GB)" } },
    { "Basse (4 Go)", { "Low (4 GB)", "Basse (4 Go)", "Baja (4 GB)", "Niedrig (4 GB)", "Bassa (4 GB)", "Baixa (4 GB)", "Niskie (4 GB)", "Laag (4 GB)", "Низкое (4 ГБ)", "低 (4 GB)", "낮음 (4 GB)", "低 (4 GB)", "低 (4 GB)" } },
    { "Cinématique", { "Cinematic", "Cinématique", "Cinemático", "Kino", "Cinematografica", "Cinematográfico", "Kinowy", "Filmisch", "Кино", "シネマティック", "시네마틱", "电影", "電影" } },
    { "Illimitée", { "Unlimited", "Illimitée", "Sin límite", "Unbegrenzt", "Illimitato", "Ilimitado", "Bez limitu", "Onbeperkt", "Без лимита", "無制限", "제한 없음", "无限制", "無限制" } },
    { "Sans déchirure (Mailbox)", { "No tearing (Mailbox)", "Sans déchirure (Mailbox)", "Sin tearing (Mailbox)", "Kein Tearing (Mailbox)", "Senza tearing (Mailbox)", "Sem tearing (Mailbox)", "Bez rozrywania (Mailbox)", "Geen tearing (Mailbox)", "Без разрывов (Mailbox)", "ティアリングなし (Mailbox)", "티어링 없음 (Mailbox)", "无撕裂 (Mailbox)", "無撕裂 (Mailbox)" } },
    { "Désactivé (Immediate)", { "Off (Immediate)", "Désactivé (Immediate)", "Desactivado (Immediate)", "Aus (Immediate)", "Disattivato (Immediate)", "Desativado (Immediate)", "Wył. (Immediate)", "Uit (Immediate)", "Выкл. (Immediate)", "オフ (Immediate)", "끄기 (Immediate)", "关 (Immediate)", "關 (Immediate)" } },
    { "Petite", { "Small", "Petite", "Pequeño", "Klein", "Piccolo", "Pequeno", "Mały", "Klein", "Маленький", "小", "작게", "小", "小" } },
    { "Moyenne", { "Medium", "Moyenne", "Mediano", "Mittel", "Medio", "Médio", "Średni", "Gemiddeld", "Средний", "中", "보통", "中", "中" } },
    { "Grande", { "Large", "Grande", "Grande", "Groß", "Grande", "Grande", "Duży", "Groot", "Большой", "大", "크게", "大", "大" } },
    { "Caché", { "Hidden", "Caché", "Oculto", "Ausgeblendet", "Nascosto", "Oculto", "Ukryty", "Verborgen", "Скрыт", "非表示", "숨김", "隐藏", "隱藏" } },
    { "Fps seuls", { "FPS only", "Fps seuls", "Solo FPS", "Nur FPS", "Solo FPS", "Apenas FPS", "Tylko FPS", "Alleen FPS", "Только FPS", "FPSのみ", "FPS만", "仅帧率", "僅幀率" } },
    { "Fps + temps d’image", { "FPS + frame time", "Fps + temps d’image", "FPS + tiempo", "FPS + Framezeit", "FPS + tempo", "FPS + tempo", "FPS + czas klatki", "FPS + frametijd", "FPS + время кадра", "FPS + フレーム時間", "FPS + 프레임 시간", "帧率 + 帧时间", "幀率 + 幀時間" } },
    { "Graphique", { "Graph", "Graphique", "Gráfico", "Diagramm", "Grafico", "Gráfico", "Wykres", "Grafiek", "График", "グラフ", "그래프", "曲线图", "曲線圖" } },
    { "Complet", { "Full", "Complet", "Completo", "Vollständig", "Completo", "Completo", "Pełny", "Volledig", "Полный", "詳細", "전체", "完整", "完整" } },
    { "En haut à gauche", { "Top left", "En haut à gauche", "Arriba izquierda", "Oben links", "In alto a sinistra", "Superior esquerdo", "Lewy górny", "Linksboven", "Вверху слева", "左上", "왼쪽 상단", "左上角", "左上角" } },
    { "En haut à droite", { "Top right", "En haut à droite", "Arriba derecha", "Oben rechts", "In alto a destra", "Superior direito", "Prawy górny", "Rechtsboven", "Вверху справа", "右上", "오른쪽 상단", "右上角", "右上角" } },
    { "En bas à gauche", { "Bottom left", "En bas à gauche", "Abajo izquierda", "Unten links", "In basso a sinistra", "Inferior esquerdo", "Lewy dolny", "Linksonder", "Внизу слева", "左下", "왼쪽 하단", "左下角", "左下角" } },
    { "En bas à droite", { "Bottom right", "En bas à droite", "Abajo derecha", "Unten rechts", "In basso a destra", "Inferior direito", "Prawy dolny", "Rechtsonder", "Внизу справа", "右下", "오른쪽 하단", "右下角", "右下角" } },
    { "Inser", { "Insert", "Inser", "Insert", "Einfg", "Ins", "Insert", "Insert", "Insert", "Insert", "Insert", "Insert", "Insert", "Insert" } },
    { "Par défaut du jeu", { "Game default", "Par défaut du jeu", "Predeterminado", "Spielstandard", "Predefinito gioco", "Padrão do jogo", "Domyślne gry", "Spelstandaard", "По умолчанию", "ゲーム既定", "게임 기본값", "游戏默认", "遊戲預設" } },
    { "Stéréo (AudioOut2)", { "Stereo (AudioOut2)", "Stéréo (AudioOut2)", "Estéreo (AudioOut2)", "Stereo (AudioOut2)", "Stereo (AudioOut2)", "Estéreo (AudioOut2)", "Stereo (AudioOut2)", "Stereo (AudioOut2)", "Стерео (AudioOut2)", "ステレオ (AudioOut2)", "스테레오 (AudioOut2)", "立体声 (AudioOut2)", "立體聲 (AudioOut2)" } },

    // Bottom bar & Session actions
    { "Choisir", { "Select", "Choisir", "Seleccionar", "Auswählen", "Seleziona", "Selecionar", "Wybierz", "Selecteren", "Выбор", "選択", "선택", "选择", "選擇" } },
    { "Changer", { "Change", "Changer", "Cambiar", "Ändern", "Cambia", "Alterar", "Zmień", "Wijzigen", "Изменить", "変更", "변경", "更改", "變更" } },
    { "Onglets", { "Tabs", "Onglets", "Pestañas", "Tabs", "Schede", "Abas", "Karty", "Tabbladen", "Вкладки", "タブ", "탭", "标签页", "分頁" } },
    { "Fermer", { "Close", "Fermer", "Cerrar", "Schließen", "Chiudi", "Fechar", "Zamknij", "Sluiten", "Закрыть", "閉じる", "닫기", "关闭", "關閉" } },
    { "Redémarrer", { "Restart", "Redémarrer", "Reiniciar", "Neustarten", "Riavvia", "Reiniciar", "Restart", "Herstarten", "Перезапуск", "再起動", "재시작", "重启", "重啟" } },
    { "Quitter", { "Quit", "Quitter", "Salir", "Beenden", "Esci", "Sair", "Wyjdź", "Afsluiten", "Выход", "終了", "종료", "退出", "結束" } },
    { "Confirmer ?", { "Confirm?", "Confirmer ?", "¿Confirmar?", "Bestätigen?", "Confermare?", "Confirmar?", "Potwierdzić?", "Bevestigen?", "Подтвердить?", "確認しますか？", "확인하시겠습니까?", "确认？", "確認？" } },
    { "Échap", { "Esc", "Échap", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc", "Esc" } },
    { "Entrée", { "Enter", "Entrée", "Intro", "Eingabe", "Invio", "Enter", "Enter", "Enter", "Enter", "Enter", "Enter", "回车", "Enter" } },
    { "redémarrage", { "restart", "redémarrage", "reinicio", "Neustart", "riavvio", "reinício", "restart", "herstart", "перезапуск", "再起動", "재시작", "需重启", "需重啟" } },
    { "Go", { "GB", "Go", "GB", "GB", "GB", "GB", "GB", "GB", "ГБ", "GB", "GB", "GB", "GB" } },
    { "en pause", { "paused", "en pause", "en pausa", "pausiert", "in pausa", "pausado", "wstrzymane", "gepauzeerd", "пауза", "一時停止", "일시 중지", "已暂停", "已暫停" } },
    { "Rien encore dans cet onglet.", { "Nothing in this tab yet.", "Rien encore dans cet onglet.", "Nada en esta pestaña todavía.", "Noch nichts in diesem Tab.", "Ancora nulla in questa scheda.", "Nada nesta aba ainda.", "Nic jeszcze w tej zakładce.", "Nog niets op dit tabblad.", "На этой вкладке пока пусто.", "このタブにはまだ項目がありません。", "이 탭에는 아직 항목이 없습니다.", "此标签页暂无内容。", "此分頁尚無內容。" } },
};

inline const char* Lookup(const char* key, int lang) {
    if (!key) return "";
    if (lang < 0 || lang >= kLangCount) lang = 0;
    static const auto map = [] {
        std::unordered_map<std::string_view, const Entry*> m;
        m.reserve(std::size(kTable));
        for (const auto& e : kTable) m.emplace(e.key, &e);
        return m;
    }();
    if (const auto it = map.find(key); it != map.end()) {
        if (it->second->tr[lang] && *it->second->tr[lang]) return it->second->tr[lang];
        if (it->second->tr[0] && *it->second->tr[0]) return it->second->tr[0];
    }
    return nullptr;
}

template <typename Builder>
inline void AddAllGlyphs(Builder& builder) {
    for (const char* name : kLangNames) builder.AddText(name);
    for (const auto& e : kTable) {
        for (int i = 0; i < kLangCount; ++i) {
            if (e.tr[i]) builder.AddText(e.tr[i]);
        }
    }
}

} // namespace MenuI18n
