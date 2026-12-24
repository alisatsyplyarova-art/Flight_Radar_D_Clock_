# Flight Radar-D & Clock — регистрация и API-ключи / API keys and registration

**Версия прошивки / Firmware version: 2.1.32**

Файл содержит две части: русскую и английскую. Они совпадают с разделом 9 руководства пользователя. Не публикуйте `Client Secret`, токены и ключи API.

The file has two parts: Russian and English. They match section 9 of the user manual. Do not publish `Client Secret`, tokens or API keys.

---

## Русская версия

### 9. Регистрация и API-ключи

Ниже — пошаговая регистрация для сервисов, которым нужны учётные данные. Адреса и названия разделов на сайтах со временем меняются, поэтому при расхождении ориентируйтесь на официальную справку сервиса. Не отправляйте ключи на сторонние сайты и не публикуйте их.

#### 9.1. OpenSky Network (бесплатно, OAuth2)

1. Откройте официальный сайт **opensky-network.org** и зарегистрируйтесь или войдите в аккаунт.
2. На странице аккаунта [**opensky-network.org/my-opensky/account**](https://opensky-network.org/my-opensky/account) найдите раздел **API Clients** и создайте новый API-клиент.
3. Скачайте выданный файл **credentials.json**. Он содержит поля `clientId` и `clientSecret`.
4. На приборе откройте **«Источники данных» → OpenSky → «Загрузить credentials.json»**, выберите файл и подтвердите.
5. Если не хотите загружать файл, введите Client ID вручную, а Client Secret — в защищённое поле на странице источников.
6. Проверьте, что флажок **«Использовать OpenSky»** установлен, и нажмите «Сохранить».

> OpenSky использует OAuth2 Client Credentials. Логин и пароль от сайта для прибора не подходят — нужны именно Client ID и Client Secret API-клиента. Официальная документация по авторизации: openskynetwork.github.io/opensky-api/rest.html

#### 9.2. Flightradar24 API (платный)

> Для этого источника нужна **отдельная подписка именно на API** с API-кредитами. Обычная подписка на сайт Flightradar24 доступа к API не даёт.

1. Откройте портал Flightradar24 API (fr24api.flightradar24.com) и создайте аккаунт или войдите.
2. Перейдите в раздел **Subscription & credits** и выберите и активируйте API-план.
3. Откройте **Key management** и нажмите **Create token**. Сохраните токен сразу в надёжном месте — значение может больше не показываться.
4. На приборе откройте «Источники данных» → Flightradar24, вставьте токен в поле **API token** и нажмите «Сохранить».

> **Следите за кредитами.** При опросе раз в 60 секунд получается 43 200 запросов за 30 дней, а в плане за 9 $ в месяц только 30 000 кредитов (на декабрь 2026 года). Поставьте интервал не меньше 120 секунд: это 21 600 запросов. Запрос может стоить больше одного кредита, проверьте расход в личном кабинете. Пока работает FR24 Live Feed, этот источник ждёт и кредиты не тратит.

Документация: fr24api.flightradar24.com/docs/getting-started и fr24api.flightradar24.com/docs/authentication

#### 9.3. OpenWeatherMap (погода, бесплатный ключ)

1. Откройте сайт **openweathermap.org** и зарегистрируйтесь.
2. Подтвердите адрес электронной почты: письмо приходит на почту, которую вы указали.
3. В личном кабинете откройте раздел **API keys** и скопируйте ключ. Новый ключ начинает работать не сразу, иногда только через 2 часа. До этого сервис отвечает ошибкой 401. Менять ничего не нужно, просто подождите.
4. На приборе откройте «Источники» → «Настройка источников погоды», выберите OpenWeatherMap и вставьте ключ в поле. Нажмите «Сохранить».

По описанию в этой инструкции бесплатный тариф не требует карты, но условия могут меняться — проверьте их на сайте перед регистрацией.

#### 9.4. WeatherStack (погода, бесплатный ключ)

1. Откройте сайт **weatherstack.com** и зарегистрируйтесь на бесплатный тариф.
2. Скопируйте **Access Key** из личного кабинета.
3. На приборе откройте «Настройка источников погоды», выберите WeatherStack и вставьте ключ. Нажмите «Сохранить».

На странице регистрации есть поля банковской карты. Если без них зарегистрироваться не получается, а вводить карту не хочется, выберите Open-Meteo, NOAA METAR или OpenWeatherMap.

Бесплатный тариф ограничен количеством запросов в месяц, поэтому прибор обновляет погоду раз в 8 часов.

#### 9.5. Источники без ключей

Для этих источников регистрация не нужна: **Open-Meteo**, **NOAA METAR** (aviationweather.gov), **adsb.fi**, **airplanes.live**, **adsb.lol**, **adsb.one**, **FR24 Live Feed**, **FR24 Standard API**. Соблюдайте лимиты и условия использования каждого сервиса.

#### 9.6. Где хранятся ключи

- Ключи и токены хранятся в памяти прибора.
- В **обычную** резервную копию ключи не попадают. В **полную** копию они входят, она зашифрована вашим паролем (см. раздел 13).
- Файл **credentials.json** от OpenSky — секретный. Не публикуйте его и не отправляйте посторонним.

#### 9.7. Карта Stadia Maps (страница «Самолёты поблизости»)

- Карта нужна только для страницы **/aircraft**. На радар на дисплее прибора она не влияет.
- Зарегистрируйтесь на [**client.stadiamaps.com**](https://client.stadiamaps.com/) и создайте API-ключ. В [личном кабинете](https://client.stadiamaps.com/) можно ограничить ключ по домену или IP.
- Вставьте ключ в раздел «Карта (Stadia Maps)» на странице **/aircraft** и нажмите «Сохранить ключ». Ключ хранится в памяти прибора и попадает только в полную резервную копию.
- Карту загружает браузер компьютера или телефона, на котором открыта страница. Поэтому на этом устройстве должен быть интернет.
- Бесплатный тариф Stadia Maps только для разработки, оценки и некоммерческого использования. Для коммерческого проекта нужен платный план.
- Значок самолёта на карте: «Самолёт» или «Треугольник». Выбор запоминается в этом браузере. Выбранный борт показан зелёным и крупнее остальных.
- Клик по значку на карте выделяет борт на приборе и показывает его данные. Подписи на карте такие же, как на радаре: строки и единицы берутся из настроек подписей.

#### 9.8. FlyItalyADSB (бесплатный ключ)

1. На приборе откройте «Источники данных», найдите карточку FlyItalyADSB и нажмите «Получить ключ». Откроется сайт **flyitalyadsb.com**.
2. Нажмите **Get free API key** и ответьте на короткие вопросы о том, для чего нужен ключ.
3. Войдите через Google или GitHub либо введите e-mail и код из письма.
4. Скопируйте ключ и сохраните его: сайт показывает его один раз.
5. Вставьте ключ в поле карточки FlyItalyADSB, поставьте галочку «Использовать FlyItalyADSB» и нажмите «Сохранить».

---

## English version

### 9. Registration and API keys

Below are step-by-step instructions for services that need credentials. Site addresses and section names change over time, so if something differs, follow the service's official help. Do not send keys to third-party sites and do not publish them.

#### 9.1. OpenSky Network (free, OAuth2)

1. Open the official site **opensky-network.org** and sign up or log in.
2. On your account page [**opensky-network.org/my-opensky/account**](https://opensky-network.org/my-opensky/account) find the **API Clients** section and create a new API client.
3. Download the issued file **credentials.json**. It contains the fields `clientId` and `clientSecret`.
4. On the device open **Data sources → OpenSky → "Upload credentials.json"**, choose the file and confirm.
5. If you do not want to upload the file, type the Client ID manually and enter the Client Secret in the protected field on the sources page.
6. Make sure the **"Use OpenSky"** checkbox is ticked and press "Save".

> OpenSky uses OAuth2 Client Credentials. Your website login and password do not work for the device — you need the Client ID and Client Secret of the API client. Official authentication documentation: openskynetwork.github.io/opensky-api/rest.html

#### 9.2. Flightradar24 API (paid)

> This source needs a **separate API subscription** with API credits. A regular Flightradar24 website subscription does not give API access.

1. Open the Flightradar24 API portal (fr24api.flightradar24.com), sign up or log in.
2. Go to **Subscription & credits** and choose and activate an API plan.
3. Open **Key management** and press **Create token**. Save the token somewhere safe immediately — the value may not be shown again.
4. On the device open Data sources → Flightradar24, paste the token into the **API token** field and press "Save".

> **Watch your credits.** Polling every 60 seconds makes 43,200 requests in 30 days, while the $9 per month plan has only 30,000 credits (as of December 2026). Set the interval to at least 120 seconds: that is 21,600 requests. A request may cost more than one credit, so check the usage in your account. While FR24 Live Feed works, this source waits and uses no credits.

Documentation: fr24api.flightradar24.com/docs/getting-started and fr24api.flightradar24.com/docs/authentication

#### 9.3. OpenWeatherMap (weather, free key)

1. Open **openweathermap.org** and sign up.
2. Confirm your email address: the message is sent to the address you entered.
3. In your account open the **API keys** section and copy the key. A new key does not work at once, sometimes only after 2 hours. Until then the service answers with error 401. Do not change anything, just wait.
4. On the device open "Sources" → "Weather provider settings", choose OpenWeatherMap and paste the key. Press "Save".

As described in this manual, the free plan does not require a card, but terms can change — check them on the site before signing up.

#### 9.4. WeatherStack (weather, free key)

1. Open **weatherstack.com** and sign up for the free plan.
2. Copy the **Access Key** from your account dashboard.
3. On the device open "Weather provider settings", choose WeatherStack and paste the key. Press "Save".

The sign-up page has bank card fields. If you cannot register without them and do not want to enter a card, choose Open-Meteo, NOAA METAR or OpenWeatherMap.

The free plan is limited in requests per month, so the device updates the weather every 8 hours.

#### 9.5. Sources without keys

No registration is needed for: **Open-Meteo**, **NOAA METAR** (aviationweather.gov), **adsb.fi**, **airplanes.live**, **adsb.lol**, **adsb.one**, **FR24 Live Feed**, **FR24 Standard API**. Follow the limits and terms of each service.

#### 9.6. Where keys are stored

- Keys and tokens are stored in the device memory.
- Keys are not included in a **standard** backup. A **full** backup contains them and is encrypted with your password (see section 13).
- The OpenSky **credentials.json** file is secret. Do not publish it or send it to anyone.

#### 9.7. Stadia Maps map (nearby aircraft page)

- The map is used only on the **/aircraft** page. It does not affect the radar on the device display.
- Register at [**client.stadiamaps.com**](https://client.stadiamaps.com/) and create an API key. In the [dashboard](https://client.stadiamaps.com/) you can restrict the key by domain or IP.
- Paste the key into the "Map (Stadia Maps)" section of the **/aircraft** page and click "Save key". The key is kept in the device memory and is included only in a full backup.
- The map is loaded by the browser of the computer or phone where the page is open, so that device needs internet access.
- The free Stadia Maps plan is for development, evaluation and non-commercial use only. A commercial project needs a paid plan.
- Aircraft icon on the map: "Plane" or "Triangle". The choice is remembered in this browser. The selected aircraft is shown in green and larger.
- Clicking an aircraft icon on the map highlights it on the device and shows its details. Map labels use the same lines and units as the radar label settings.

#### 9.8. FlyItalyADSB (free key)

1. On the device open "Data sources", find the FlyItalyADSB card and press "Get a key". The **flyitalyadsb.com** site opens.
2. Press **Get free API key** and answer a few short questions about what the key is for.
3. Sign in with Google or GitHub, or enter your e-mail and the code from the message.
4. Copy the key and save it: the site shows it only once.
5. Paste the key into the FlyItalyADSB card, tick "Use FlyItalyADSB" and press "Save".
